// SPDX-License-Identifier: GPL-3.0-or-later
//
// GS backend on the GPU: local memory lives in a Vulkan storage buffer and
// compute shaders do what the software reference does (transfers, CLUT
// loads and the pixel pipeline), with the same memory swizzles. Primitives
// are batched into runs that share FRAME/ZBUF and drawn tile by tile, each
// pixel walking the run in GS order, so results match the reference.
#pragma once
#include <cstdint>
#include <memory>
#include <string>

#include "gpu/vulkan_device.h"
#include "gs/backend.h"

namespace ballas::gs {

class VulkanBackend final : public Backend {
 public:
  struct Options {
    // Resolution as a multiple of the PS2's (1 to 4): frames are drawn with
    // this many samples per pixel along each axis and shown at that size.
    unsigned scale = 1;
    // Anti-aliasing: 2 draws twice as many samples again along each axis and
    // averages them down to `scale` (1 = off).
    unsigned aa = 1;
    // Horizontal resolution over the vertical one (1 to 2): more sub-samples
    // across than down, for frames the display stretches wider than 4:3
    // (4/3 for the game's 16:9 mode). Rounded to whole sub-samples.
    float horizontal = 1.0f;
    // The height in pixels the frame can end up shown at (the screen's), or
    // 0 when unknown. Sub-samples are capped at two per screen pixel along
    // each axis: more cost GPU time for nothing (scale 3 with anti-aliasing
    // is 2688 rows for a 1080-row screen), so anti-aliasing then adds only
    // as many as fit.
    unsigned output_height = 0;
    // The Vulkan device to run on (shared with the high-level renderer);
    // null creates one.
    std::shared_ptr<gpu::VulkanDevice> device;
  };
  // Returns nullptr (and fills *error) when no suitable Vulkan device exists.
  static std::unique_ptr<VulkanBackend> create(const Options& options, std::string* error);
  ~VulkanBackend() override;

  void draw(const DrawState& state, const DrawPrim& prim) override;
  void upload(uint64_t bitbltbuf, uint64_t trxpos, uint64_t trxreg, uint32_t first,
              const std::vector<uint32_t>& pixels) override;
  void copy_local(uint64_t bitbltbuf, uint64_t trxpos, uint64_t trxreg) override;
  void load_clut(uint64_t tex0, uint64_t texclut) override;
  void inject(uint64_t frame, uint64_t zbuf, uint32_t width, uint32_t height, const Layer& layer) override;
  void sync(Memory& mem) override;
  bool display(const DisplayRegs& regs, bool full_colour, bool late, std::vector<uint32_t>& rgba, int& width,
               int& height) override;
  bool display_on_device(const DisplayRegs& regs, bool full_colour, uint64_t& buffer, int& width,
                         int& height) override;
  // The displayed image's height as a multiple of the PS2's.
  int scale() const;
  // GPU time of every batch finished so far, in ms (-1 when the GPU cannot
  // time them). Batches count once the CPU has waited for them.
  double gpu_ms() const;
  // Time the CPU has spent waiting for batches to finish, in ms.
  double wait_ms() const;
  // The sub-samples a pixel gets along x and y with these options (also the
  // size of a layer to merge, per GS pixel).
  static void samples(const Options& options, uint32_t& x, uint32_t& y);
  static constexpr uint32_t kMaxSamples = 64;

  // Replaces local memory with `mem` (for tests and state loads).
  void load_memory(const Memory& mem);

 private:
  struct Impl;
  explicit VulkanBackend(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

}  // namespace ballas::gs
