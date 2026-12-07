// SPDX-License-Identifier: GPL-3.0-or-later
//
// GS backend on the GPU: local memory lives in a Vulkan storage buffer and
// compute shaders do what the software reference does (transfers, CLUT
// loads and the pixel pipeline), with the same memory swizzles. Primitives
// are batched into runs that share FRAME/ZBUF and drawn tile by tile, each
// pixel walking the run in GS order, so results match the reference.
#pragma once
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
  // The displayed image's size as a multiple of the PS2's.
  int scale() const;

  // Replaces local memory with `mem` (for tests and state loads).
  void load_memory(const Memory& mem);

 private:
  struct Impl;
  explicit VulkanBackend(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

}  // namespace ballas::gs
