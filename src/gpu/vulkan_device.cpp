// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpu/vulkan_device.h"

#include <cstdio>
#include <cstdlib>
#include <vector>

namespace ballas::gpu {

std::shared_ptr<VulkanDevice> VulkanDevice::create(std::string* error, const Window* window) {
  auto fail = [error](const char* what) {
    if (error) *error = what;
    return std::shared_ptr<VulkanDevice>();
  };
  std::shared_ptr<VulkanDevice> d(new VulkanDevice());
  VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  app.pApplicationName = "ProjectBallas";
  app.apiVersion = VK_API_VERSION_1_1;
  VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  ici.pApplicationInfo = &app;
  if (window) {
    ici.enabledExtensionCount = uint32_t(window->instance_extensions.size());
    ici.ppEnabledExtensionNames = window->instance_extensions.data();
  }
  const char* layer = "VK_LAYER_KHRONOS_validation";
  if (std::getenv("BALLAS_VK_VALIDATION")) {
    ici.enabledLayerCount = 1;
    ici.ppEnabledLayerNames = &layer;
  }
  if (vkCreateInstance(&ici, nullptr, &d->instance_) != VK_SUCCESS) return fail("vkCreateInstance failed");
  if (window) {
    d->surface_ = window->make_surface(d->instance_);
    if (!d->surface_) return fail("the window's Vulkan surface could not be made");
  }

  uint32_t n = 0;
  vkEnumeratePhysicalDevices(d->instance_, &n, nullptr);
  std::vector<VkPhysicalDevice> gpus(n);
  vkEnumeratePhysicalDevices(d->instance_, &n, gpus.data());
  int best = -1;
  for (VkPhysicalDevice g : gpus) {
    VkPhysicalDeviceFeatures f;
    vkGetPhysicalDeviceFeatures(g, &f);
    if (!f.shaderInt64 || !f.shaderFloat64) continue;
    uint32_t qn = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(g, &qn, nullptr);
    std::vector<VkQueueFamilyProperties> qs(qn);
    vkGetPhysicalDeviceQueueFamilyProperties(g, &qn, qs.data());
    for (uint32_t i = 0; i < qn; ++i) {
      const VkQueueFlags want = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
      if ((qs[i].queueFlags & want) != want) continue;
      if (d->surface_) {
        VkBool32 present = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR(g, i, d->surface_, &present);
        if (!present) continue;
      }
      VkPhysicalDeviceProperties props;
      vkGetPhysicalDeviceProperties(g, &props);
      const int score = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 2 : 1;
      if (score > best) {
        best = score;
        d->gpu_ = g;
        d->queue_family_ = i;
      }
      break;
    }
  }
  if (!d->gpu_)
    return fail(window ? "no Vulkan device with graphics, compute, shaderInt64, shaderFloat64 and presenting to the window"
                       : "no Vulkan device with graphics, compute, shaderInt64 and shaderFloat64");
  vkGetPhysicalDeviceProperties(d->gpu_, &d->props_);
  vkGetPhysicalDeviceMemoryProperties(d->gpu_, &d->mem_props_);
  VkPhysicalDeviceFeatures have;
  vkGetPhysicalDeviceFeatures(d->gpu_, &have);
  d->anisotropy_ = have.samplerAnisotropy;
  d->independent_blend_ = have.independentBlend;
  d->fill_mode_non_solid_ = have.fillModeNonSolid;

  const float prio = 1.0f;
  VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
  qci.queueFamilyIndex = d->queue_family_;
  qci.queueCount = 1;
  qci.pQueuePriorities = &prio;
  VkPhysicalDeviceFeatures feats{};
  feats.shaderInt64 = VK_TRUE;
  feats.shaderFloat64 = VK_TRUE;
  feats.samplerAnisotropy = have.samplerAnisotropy;
  feats.independentBlend = have.independentBlend;
  feats.fillModeNonSolid = have.fillModeNonSolid;
  VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
  dci.queueCreateInfoCount = 1;
  dci.pQueueCreateInfos = &qci;
  dci.pEnabledFeatures = &feats;
  const char* swapchain = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
  if (window) {
    dci.enabledExtensionCount = 1;
    dci.ppEnabledExtensionNames = &swapchain;
  }
  if (vkCreateDevice(d->gpu_, &dci, nullptr, &d->device_) != VK_SUCCESS) return fail("vkCreateDevice failed");
  vkGetDeviceQueue(d->device_, d->queue_family_, 0, &d->queue_);
  std::fprintf(stderr, "[gpu] Vulkan device: %s\n", d->props_.deviceName);
  return d;
}

VulkanDevice::~VulkanDevice() {
  if (device_) {
    vkDeviceWaitIdle(device_);
    vkDestroyDevice(device_, nullptr);
  }
  if (surface_) vkDestroySurfaceKHR(instance_, surface_, nullptr);
  if (instance_) vkDestroyInstance(instance_, nullptr);
}

uint32_t VulkanDevice::memory_type(uint32_t bits, VkMemoryPropertyFlags want) const {
  for (uint32_t i = 0; i < mem_props_.memoryTypeCount; ++i)
    if ((bits & (1u << i)) && (mem_props_.memoryTypes[i].propertyFlags & want) == want) return i;
  return UINT32_MAX;
}

}  // namespace ballas::gpu
