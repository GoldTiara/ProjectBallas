// SPDX-License-Identifier: GPL-3.0-or-later
//
// One Vulkan device shared by the GPU renderers (the GS backend and the
// high-level renderer), so they can hand each other buffers without a trip
// through host memory. It has one queue that does graphics, compute and
// transfers; both renderers submit to it from the emulator's thread, so work
// runs in submission order and a pipeline barrier at the start of a command
// buffer orders it after everything submitted before.
#pragma once
#include <vulkan/vulkan.h>

#include <memory>
#include <string>

namespace ballas::gpu {

class VulkanDevice {
 public:
  // Picks a GPU with a queue for graphics and compute and with shaderInt64
  // and shaderFloat64 (the GS backend's shaders need them), preferring a
  // discrete one. Returns nullptr and fills *error when there is none.
  static std::shared_ptr<VulkanDevice> create(std::string* error);
  ~VulkanDevice();
  VulkanDevice(const VulkanDevice&) = delete;
  VulkanDevice& operator=(const VulkanDevice&) = delete;

  VkInstance instance() const { return instance_; }
  VkPhysicalDevice gpu() const { return gpu_; }
  VkDevice device() const { return device_; }
  VkQueue queue() const { return queue_; }
  uint32_t queue_family() const { return queue_family_; }
  const VkPhysicalDeviceProperties& properties() const { return props_; }
  const VkPhysicalDeviceMemoryProperties& memory_properties() const { return mem_props_; }
  bool anisotropy() const { return anisotropy_; }  // samplerAnisotropy is enabled
  bool independent_blend() const { return independent_blend_; }  // independentBlend is enabled
  bool fill_mode_non_solid() const { return fill_mode_non_solid_; }  // line polygons (wireframe) are enabled

  // A memory type with all of `want` among `bits`, or UINT32_MAX.
  uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags want) const;

 private:
  VulkanDevice() = default;
  VkInstance instance_ = VK_NULL_HANDLE;
  VkPhysicalDevice gpu_ = VK_NULL_HANDLE;
  VkDevice device_ = VK_NULL_HANDLE;
  VkQueue queue_ = VK_NULL_HANDLE;
  uint32_t queue_family_ = 0;
  VkPhysicalDeviceProperties props_{};
  VkPhysicalDeviceMemoryProperties mem_props_{};
  bool anisotropy_ = false;
  bool independent_blend_ = false;
  bool fill_mode_non_solid_ = false;
};

}  // namespace ballas::gpu
