// SPDX-License-Identifier: GPL-3.0-or-later
//
// The high-level renderer's GPU side: draws a collected Frame with a Vulkan
// raster pipeline at any resolution, with multisampling, mipmaps and
// anisotropic filtering, and reads the image back.
//
// Stage 3 of the plan (docs/ARCHITECTURE.md): a debug view that shows the
// game's world drawn natively next to the PS2 renderer's frame. Geometry is
// shaded with its texture, prelight and material colour only; lighting, the
// day/night blend, transparency order and effects come in later stages.
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "gpu/vulkan_device.h"
#include "hlr/frame.h"

namespace ballas::hlr {

class VulkanRenderer {
 public:
  struct Options {
    uint32_t width = 1440, height = 1080;
    uint32_t msaa = 4;         // samples per pixel (rounded down to what the GPU has)
    float anisotropy = 16.0f;  // 1 = off
    // Also draws the depth the PS2 would have drawn each pixel with (see
    // render), for merging into the PS2 renderer's frame. Turns MSAA off:
    // the GS renderer's own sub-samples anti-alias the merged image.
    bool gs_depth = false;
    // The Vulkan device to run on (shared with the GS backend); null creates one.
    std::shared_ptr<gpu::VulkanDevice> device;
  };
  // Returns nullptr (and fills *error) when no suitable Vulkan device exists.
  static std::unique_ptr<VulkanRenderer> create(const Options& options, std::string* error);
  ~VulkanRenderer();

  // Draws `frame`, decoding through `cache` what the GPU does not hold yet,
  // and returns the image as RGBA8 (R in the low byte). With `gs_depth`, also
  // returns each pixel's GS depth from the game's camera (Options::gs_depth),
  // 0 where nothing was drawn.
  bool render(const Guest& g, const Frame& frame, SceneCache& cache, std::vector<uint32_t>& rgba, int& width,
              int& height, std::vector<uint32_t>* gs_depth = nullptr);

  // With Options::gs_depth: draws `frame` and leaves its image and GS depth
  // on the GPU in layer_buffer() (width x height RGBA8 values, then as many
  // depth values), for a GS backend on the same device to merge. Returns
  // without waiting for the GPU: work submitted to the device's queue after
  // this sees the result.
  bool render_layer(const Guest& g, const Frame& frame, SceneCache& cache);
  uint64_t layer_buffer() const;  // a VkBuffer
  uint32_t width() const;
  uint32_t height() const;

  // Developer views (the developer menu's Debug tab, --hlr-debug): what the
  // world's pixels show in place of the game's shading. Everything the GS
  // draws on top (HUD, the colour filter) stays as it is.
  enum class DebugView : int {
    kFinal,      // the game's shading
    kAlbedo,     // texture times material colour, unlit
    kTexture,    // the texture alone
    kLighting,   // the light each vertex gets: prelight, or RenderWare's lights
    kPrelight,   // the day vertex colours
    kNight,      // the night vertex colours
    kNormals,    // camera-space normals
    kMatcap,     // a clay material lit from the camera, to read shapes
    kUv,         // texture coordinates
    kDepth,      // distance from the camera
    kFog,        // how much fog each pixel gets
    kReflection, // the MatFX environment map's contribution
    kMipLevel,   // the mipmap level sampled
    kDraws,      // a colour per draw
    kPipelines,  // which of the game's pipelines a draw belongs to
    kAlpha,      // the alpha that cut-outs and blending use
    kCount
  };
  struct DebugViewInfo {
    const char* key;    // for --hlr-debug
    const char* label;  // for the menu
    const char* help;
  };
  static const DebugViewInfo& debug_view_info(DebugView v);
  void set_debug_view(DebugView v);
  DebugView debug_view() const;
  // Draws the world's triangles as lines; false when the GPU cannot.
  bool set_wireframe(bool on);
  bool wireframe() const;

  struct Stats {
    uint32_t draws = 0, triangles = 0, skipped = 0;
    uint32_t geometries = 0, textures = 0;  // held on the GPU
    double cpu_ms = 0;       // building and recording the frame
    double gpu_wait_ms = 0;  // waiting for the GPU: the previous frame's work, and this one's when read back
  };
  const Stats& stats() const { return stats_; }

 private:
  struct Impl;
  explicit VulkanRenderer(std::unique_ptr<Impl> impl);
  bool draw(const Guest& g, const Frame& frame, SceneCache& cache, bool to_layer);
  std::unique_ptr<Impl> impl_;
  Stats stats_;
};

}  // namespace ballas::hlr
