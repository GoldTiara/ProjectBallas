// SPDX-License-Identifier: GPL-3.0-or-later
#include "host/display.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

namespace ballas::host {

namespace {
constexpr uint32_t kMaxFrames = 2;  // frames in flight
}  // namespace

// Keyboard layout, close to the PC version's defaults:
//   WASD left stick, IJKL right stick (camera), arrows d-pad,
//   Space cross (sprint), Left Shift square (jump), F/Return triangle (enter
//   vehicle), E circle (attack / fire), Q L1, R R1, Z L2, C R2,
//   Return start, Backspace select.
struct KeyBind {
  SDL_Scancode key;
  uint16_t button;
};
constexpr KeyBind kKeyButtons[] = {
    {SDL_SCANCODE_UP, PadInput::kUp},         {SDL_SCANCODE_DOWN, PadInput::kDown},
    {SDL_SCANCODE_LEFT, PadInput::kLeft},     {SDL_SCANCODE_RIGHT, PadInput::kRight},
    {SDL_SCANCODE_SPACE, PadInput::kCross},   {SDL_SCANCODE_LSHIFT, PadInput::kSquare},
    {SDL_SCANCODE_F, PadInput::kTriangle},    {SDL_SCANCODE_E, PadInput::kCircle},
    {SDL_SCANCODE_Q, PadInput::kL1},          {SDL_SCANCODE_R, PadInput::kR1},
    {SDL_SCANCODE_Z, PadInput::kL2},          {SDL_SCANCODE_C, PadInput::kR2},
    {SDL_SCANCODE_RETURN, PadInput::kStart},  {SDL_SCANCODE_BACKSPACE, PadInput::kSelect},
};

constexpr struct {
  SDL_GamepadButton pad;
  uint16_t button;
} kPadButtons[] = {
    {SDL_GAMEPAD_BUTTON_SOUTH, PadInput::kCross},        {SDL_GAMEPAD_BUTTON_EAST, PadInput::kCircle},
    {SDL_GAMEPAD_BUTTON_WEST, PadInput::kSquare},        {SDL_GAMEPAD_BUTTON_NORTH, PadInput::kTriangle},
    {SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, PadInput::kL1},   {SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, PadInput::kR1},
    {SDL_GAMEPAD_BUTTON_LEFT_STICK, PadInput::kL3},      {SDL_GAMEPAD_BUTTON_RIGHT_STICK, PadInput::kR3},
    {SDL_GAMEPAD_BUTTON_START, PadInput::kStart},        {SDL_GAMEPAD_BUTTON_BACK, PadInput::kSelect},
    {SDL_GAMEPAD_BUTTON_DPAD_UP, PadInput::kUp},         {SDL_GAMEPAD_BUTTON_DPAD_DOWN, PadInput::kDown},
    {SDL_GAMEPAD_BUTTON_DPAD_LEFT, PadInput::kLeft},     {SDL_GAMEPAD_BUTTON_DPAD_RIGHT, PadInput::kRight},
};

// SDL axis (-32768..32767) to a pad stick byte (0..255, 0x80 centred).
uint8_t stick(Sint16 v) { return uint8_t(std::clamp((int(v) + 32768) >> 8, 0, 255)); }

// Two keys pulling a stick axis each way.
uint8_t key_axis(const bool* keys, SDL_Scancode neg, SDL_Scancode pos) {
  return keys[neg] == keys[pos] ? 0x80 : keys[neg] ? 0x00 : 0xFF;
}

struct Display::Impl {
  uint32_t function_keys = 0;  // bit n: Fn pressed since it was last taken
  SDL_Window* window = nullptr;
  SDL_Gamepad* gamepad = nullptr;
  PadInput input;
  VkInstance instance = VK_NULL_HANDLE;
  VkSurfaceKHR surface = VK_NULL_HANDLE;
  VkPhysicalDevice gpu = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  uint32_t queue_family = 0;
  VkQueue queue = VK_NULL_HANDLE;

  VkSwapchainKHR swapchain = VK_NULL_HANDLE;
  VkFormat swap_format = VK_FORMAT_UNDEFINED;
  VkExtent2D swap_extent{};
  std::vector<VkImage> swap_images;
  VkPresentModeKHR present_mode = VK_PRESENT_MODE_FIFO_KHR;
  bool swap_dirty = false;

  VkCommandPool pool = VK_NULL_HANDLE;
  struct Frame {
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkSemaphore acquired = VK_NULL_HANDLE;
    VkFence done = VK_NULL_HANDLE;
    VkBuffer staging = VK_NULL_HANDLE;
    VkDeviceMemory staging_mem = VK_NULL_HANDLE;
    void* staging_ptr = nullptr;
    VkDeviceSize staging_size = 0;
  };
  Frame frames[kMaxFrames];
  std::vector<VkSemaphore> rendered;  // one per swapchain image
  uint32_t frame_index = 0;

  // The source image the frame is uploaded into.
  VkImage src = VK_NULL_HANDLE;
  VkDeviceMemory src_mem = VK_NULL_HANDLE;
  int src_w = 0, src_h = 0;

  bool closed = false;

  ~Impl() { destroy(); }

  uint32_t find_memory(uint32_t type_bits, VkMemoryPropertyFlags props) const {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(gpu, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
      if ((type_bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & props) == props) return i;
    return UINT32_MAX;
  }

  bool init(const std::string& title, int width, int height, std::string* error) {
    auto fail = [error](const std::string& what) {
      if (error) *error = what;
      return false;
    };
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) return fail(std::string("SDL_Init: ") + SDL_GetError());
    window = SDL_CreateWindow(title.c_str(), width, height, SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE);
    if (!window) return fail(std::string("SDL_CreateWindow: ") + SDL_GetError());

    Uint32 ext_count = 0;
    const char* const* exts = SDL_Vulkan_GetInstanceExtensions(&ext_count);
    if (!exts) return fail(std::string("SDL_Vulkan_GetInstanceExtensions: ") + SDL_GetError());
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "ProjectBallas";
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = ext_count;
    ici.ppEnabledExtensionNames = exts;
    const char* layer = "VK_LAYER_KHRONOS_validation";
    if (SDL_getenv("BALLAS_VK_VALIDATION")) {
      ici.enabledLayerCount = 1;
      ici.ppEnabledLayerNames = &layer;
    }
    if (vkCreateInstance(&ici, nullptr, &instance) != VK_SUCCESS) return fail("vkCreateInstance failed");
    if (!SDL_Vulkan_CreateSurface(window, instance, nullptr, &surface))
      return fail(std::string("SDL_Vulkan_CreateSurface: ") + SDL_GetError());

    // First GPU with a queue that can both copy and present (prefer discrete).
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(instance, &n, nullptr);
    std::vector<VkPhysicalDevice> gpus(n);
    vkEnumeratePhysicalDevices(instance, &n, gpus.data());
    int best_score = -1;
    for (VkPhysicalDevice g : gpus) {
      uint32_t qn = 0;
      vkGetPhysicalDeviceQueueFamilyProperties(g, &qn, nullptr);
      std::vector<VkQueueFamilyProperties> qs(qn);
      vkGetPhysicalDeviceQueueFamilyProperties(g, &qn, qs.data());
      for (uint32_t i = 0; i < qn; ++i) {
        VkBool32 present = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR(g, i, surface, &present);
        if (!present || !(qs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) continue;
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(g, &props);
        const int score = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 2 : 1;
        if (score > best_score) {
          best_score = score;
          gpu = g;
          queue_family = i;
        }
        break;
      }
    }
    if (!gpu) return fail("no Vulkan device can present to the window");
    {
      VkPhysicalDeviceProperties props;
      vkGetPhysicalDeviceProperties(gpu, &props);
      std::fprintf(stderr, "[display] Vulkan device: %s\n", props.deviceName);
    }

    const float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = queue_family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    const char* dev_ext = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 1;
    dci.ppEnabledExtensionNames = &dev_ext;
    if (vkCreateDevice(gpu, &dci, nullptr, &device) != VK_SUCCESS) return fail("vkCreateDevice failed");
    vkGetDeviceQueue(device, queue_family, 0, &queue);

    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = queue_family;
    if (vkCreateCommandPool(device, &pci, nullptr, &pool) != VK_SUCCESS) return fail("vkCreateCommandPool failed");
    for (Frame& f : frames) {
      VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
      ai.commandPool = pool;
      ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
      ai.commandBufferCount = 1;
      vkAllocateCommandBuffers(device, &ai, &f.cmd);
      VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
      vkCreateSemaphore(device, &si, nullptr, &f.acquired);
      VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
      fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
      vkCreateFence(device, &fi, nullptr, &f.done);
    }
    if (!create_swapchain()) return fail("swapchain creation failed");
    return true;
  }

  bool create_swapchain() {
    VkSurfaceCapabilitiesKHR caps;
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(gpu, surface, &caps);
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
      std::fprintf(stderr, "[display] swapchain images cannot be copied to\n");
      return false;
    }
    uint32_t n = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(gpu, surface, &n, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(n);
    vkGetPhysicalDeviceSurfaceFormatsKHR(gpu, surface, &n, formats.data());
    VkSurfaceFormatKHR chosen = formats[0];
    for (const auto& f : formats)
      if ((f.format == VK_FORMAT_B8G8R8A8_UNORM || f.format == VK_FORMAT_R8G8B8A8_UNORM) &&
          f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
        chosen = f;
        break;
      }
    swap_format = chosen.format;

    // Present without waiting for the monitor when possible: the emulated
    // vblank, not the host display, paces the game.
    vkGetPhysicalDeviceSurfacePresentModesKHR(gpu, surface, &n, nullptr);
    std::vector<VkPresentModeKHR> modes(n);
    vkGetPhysicalDeviceSurfacePresentModesKHR(gpu, surface, &n, modes.data());
    present_mode = VK_PRESENT_MODE_FIFO_KHR;
    for (VkPresentModeKHR m : modes)
      if (m == VK_PRESENT_MODE_MAILBOX_KHR) present_mode = m;
    if (present_mode == VK_PRESENT_MODE_FIFO_KHR)
      for (VkPresentModeKHR m : modes)
        if (m == VK_PRESENT_MODE_IMMEDIATE_KHR) present_mode = m;

    if (caps.currentExtent.width != UINT32_MAX) {
      swap_extent = caps.currentExtent;
    } else {
      int w = 0, h = 0;
      SDL_GetWindowSizeInPixels(window, &w, &h);
      swap_extent.width = std::clamp(uint32_t(w), caps.minImageExtent.width, caps.maxImageExtent.width);
      swap_extent.height = std::clamp(uint32_t(h), caps.minImageExtent.height, caps.maxImageExtent.height);
    }
    if (swap_extent.width == 0 || swap_extent.height == 0) return true;  // minimised

    uint32_t count = std::max(caps.minImageCount + 1, 3u);
    if (caps.maxImageCount) count = std::min(count, caps.maxImageCount);
    VkSwapchainCreateInfoKHR sci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    sci.surface = surface;
    sci.minImageCount = count;
    sci.imageFormat = chosen.format;
    sci.imageColorSpace = chosen.colorSpace;
    sci.imageExtent = swap_extent;
    sci.imageArrayLayers = 1;
    sci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    sci.preTransform = caps.currentTransform;
    sci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    sci.presentMode = present_mode;
    sci.clipped = VK_TRUE;
    sci.oldSwapchain = swapchain;
    VkSwapchainKHR next = VK_NULL_HANDLE;
    if (vkCreateSwapchainKHR(device, &sci, nullptr, &next) != VK_SUCCESS) return false;
    if (swapchain) vkDestroySwapchainKHR(device, swapchain, nullptr);
    swapchain = next;
    vkGetSwapchainImagesKHR(device, swapchain, &n, nullptr);
    swap_images.resize(n);
    vkGetSwapchainImagesKHR(device, swapchain, &n, swap_images.data());
    for (VkSemaphore s : rendered) vkDestroySemaphore(device, s, nullptr);
    rendered.assign(n, VK_NULL_HANDLE);
    for (VkSemaphore& s : rendered) {
      VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
      vkCreateSemaphore(device, &si, nullptr, &s);
    }
    swap_dirty = false;
    return true;
  }

  bool ensure_staging(Frame& f, VkDeviceSize size) {
    if (f.staging_size >= size) return true;
    if (f.staging) {
      vkDestroyBuffer(device, f.staging, nullptr);
      vkFreeMemory(device, f.staging_mem, nullptr);
    }
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = size;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    if (vkCreateBuffer(device, &bi, nullptr, &f.staging) != VK_SUCCESS) return false;
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(device, f.staging, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex =
        find_memory(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (ai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(device, &ai, nullptr, &f.staging_mem) != VK_SUCCESS)
      return false;
    vkBindBufferMemory(device, f.staging, f.staging_mem, 0);
    vkMapMemory(device, f.staging_mem, 0, size, 0, &f.staging_ptr);
    f.staging_size = size;
    return true;
  }

  bool ensure_source(int w, int h) {
    if (src && src_w == w && src_h == h) return true;
    vkDeviceWaitIdle(device);
    if (src) {
      vkDestroyImage(device, src, nullptr);
      vkFreeMemory(device, src_mem, nullptr);
      src = VK_NULL_HANDLE;
    }
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = VK_FORMAT_R8G8B8A8_UNORM;
    ii.extent = {uint32_t(w), uint32_t(h), 1};
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(device, &ii, nullptr, &src) != VK_SUCCESS) return false;
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(device, src, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = find_memory(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (ai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(device, &ai, nullptr, &src_mem) != VK_SUCCESS)
      return false;
    vkBindImageMemory(device, src, src_mem, 0);
    src_w = w;
    src_h = h;
    return true;
  }

  static void barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to,
                      VkAccessFlags src_access, VkAccessFlags dst_access, VkPipelineStageFlags src_stage,
                      VkPipelineStageFlags dst_stage) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = src_access;
    b.dstAccessMask = dst_access;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, nullptr, 0, nullptr, 1, &b);
  }

  bool present(const uint32_t* rgba, int w, int h) {
    if (closed) return false;
    if (swap_dirty || !swapchain) {
      vkDeviceWaitIdle(device);
      if (!create_swapchain()) return true;
    }
    if (swap_extent.width == 0 || swap_extent.height == 0 || !swapchain) return true;
    if (!ensure_source(w, h)) return true;

    Frame& f = frames[frame_index];
    vkWaitForFences(device, 1, &f.done, VK_TRUE, UINT64_MAX);
    const VkDeviceSize bytes = VkDeviceSize(w) * VkDeviceSize(h) * 4;
    if (!ensure_staging(f, bytes)) return true;

    uint32_t image = 0;
    VkResult r = vkAcquireNextImageKHR(device, swapchain, UINT64_MAX, f.acquired, VK_NULL_HANDLE, &image);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
      swap_dirty = true;
      return true;
    }
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) return true;
    vkResetFences(device, 1, &f.done);
    std::memcpy(f.staging_ptr, rgba, size_t(bytes));

    VkCommandBuffer cmd = f.cmd;
    vkResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &bi);

    barrier(cmd, src, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {uint32_t(w), uint32_t(h), 1};
    vkCmdCopyBufferToImage(cmd, f.staging, src, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    barrier(cmd, src, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT);

    VkImage dst = swap_images[image];
    barrier(cmd, dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkClearColorValue black{};
    VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);

    // Scale to fit, keeping the 4:3 picture.
    const float sw = float(swap_extent.width), sh = float(swap_extent.height);
    float dw = sw, dh = sw * 3.0f / 4.0f;
    if (dh > sh) {
      dh = sh;
      dw = sh * 4.0f / 3.0f;
    }
    const int32_t x0 = int32_t((sw - dw) / 2), y0 = int32_t((sh - dh) / 2);
    VkImageBlit blit{};
    blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.srcOffsets[1] = {w, h, 1};
    blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.dstOffsets[0] = {x0, y0, 0};
    blit.dstOffsets[1] = {x0 + int32_t(dw), y0 + int32_t(dh), 1};
    vkCmdBlitImage(cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                   &blit, VK_FILTER_LINEAR);
    barrier(cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
            VK_ACCESS_TRANSFER_WRITE_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    vkEndCommandBuffer(cmd);

    const VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &f.acquired;
    si.pWaitDstStageMask = &wait_stage;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &rendered[image];
    vkQueueSubmit(queue, 1, &si, f.done);

    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &rendered[image];
    pi.swapchainCount = 1;
    pi.pSwapchains = &swapchain;
    pi.pImageIndices = &image;
    r = vkQueuePresentKHR(queue, &pi);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) swap_dirty = true;
    frame_index = (frame_index + 1) % kMaxFrames;
    return pump();
  }

  bool pump() {
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
      if (e.type == SDL_EVENT_QUIT || e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) closed = true;
      if (e.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED) swap_dirty = true;
      if (e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat && e.key.scancode >= SDL_SCANCODE_F1 &&
          e.key.scancode <= SDL_SCANCODE_F12)
        function_keys |= 1u << (e.key.scancode - SDL_SCANCODE_F1 + 1);
      if (e.type == SDL_EVENT_GAMEPAD_ADDED && !gamepad) {
        gamepad = SDL_OpenGamepad(e.gdevice.which);
        if (gamepad) std::fprintf(stderr, "[input] gamepad: %s\n", SDL_GetGamepadName(gamepad));
      }
      if (e.type == SDL_EVENT_GAMEPAD_REMOVED && gamepad && e.gdevice.which == SDL_GetGamepadID(gamepad)) {
        SDL_CloseGamepad(gamepad);
        gamepad = nullptr;
      }
    }
    read_input();
    return !closed;
  }

  void read_input() {
    input = PadInput{};
    if (!(SDL_GetWindowFlags(window) & SDL_WINDOW_INPUT_FOCUS)) return;
    const bool* keys = SDL_GetKeyboardState(nullptr);
    for (const KeyBind& k : kKeyButtons)
      if (keys[k.key]) input.buttons |= k.button;
    input.lx = key_axis(keys, SDL_SCANCODE_A, SDL_SCANCODE_D);
    input.ly = key_axis(keys, SDL_SCANCODE_W, SDL_SCANCODE_S);
    input.rx = key_axis(keys, SDL_SCANCODE_J, SDL_SCANCODE_L);
    input.ry = key_axis(keys, SDL_SCANCODE_I, SDL_SCANCODE_K);
    if (!gamepad) return;
    for (const auto& b : kPadButtons)
      if (SDL_GetGamepadButton(gamepad, b.pad)) input.buttons |= b.button;
    constexpr Sint16 kTrigger = 8000;
    if (SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > kTrigger) input.buttons |= PadInput::kL2;
    if (SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > kTrigger) input.buttons |= PadInput::kR2;
    // A stick the keyboard is not pushing follows the gamepad.
    auto merge = [](uint8_t& key, Sint16 axis) {
      if (key == 0x80) key = stick(axis);
    };
    merge(input.lx, SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_LEFTX));
    merge(input.ly, SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_LEFTY));
    merge(input.rx, SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_RIGHTX));
    merge(input.ry, SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_RIGHTY));
  }

  void destroy() {
    if (device) {
      vkDeviceWaitIdle(device);
      for (Frame& f : frames) {
        if (f.staging) vkDestroyBuffer(device, f.staging, nullptr);
        if (f.staging_mem) vkFreeMemory(device, f.staging_mem, nullptr);
        if (f.acquired) vkDestroySemaphore(device, f.acquired, nullptr);
        if (f.done) vkDestroyFence(device, f.done, nullptr);
      }
      for (VkSemaphore s : rendered) vkDestroySemaphore(device, s, nullptr);
      if (src) vkDestroyImage(device, src, nullptr);
      if (src_mem) vkFreeMemory(device, src_mem, nullptr);
      if (pool) vkDestroyCommandPool(device, pool, nullptr);
      if (swapchain) vkDestroySwapchainKHR(device, swapchain, nullptr);
      vkDestroyDevice(device, nullptr);
      device = VK_NULL_HANDLE;
    }
    if (surface) {
      SDL_Vulkan_DestroySurface(instance, surface, nullptr);
      surface = VK_NULL_HANDLE;
    }
    if (instance) {
      vkDestroyInstance(instance, nullptr);
      instance = VK_NULL_HANDLE;
    }
    if (gamepad) {
      SDL_CloseGamepad(gamepad);
      gamepad = nullptr;
    }
    if (window) {
      SDL_DestroyWindow(window);
      window = nullptr;
      SDL_Quit();
    }
  }
};

Display::Display() : impl_(std::make_unique<Impl>()) {}
Display::~Display() = default;

bool Display::open(const std::string& title, int width, int height, std::string* error) {
  return impl_->init(title, width, height, error);
}

bool Display::present(const uint32_t* rgba, int width, int height) { return impl_->present(rgba, width, height); }

bool Display::pump_events() { return impl_->pump(); }

bool Display::take_function_key(int n) {
  const uint32_t bit = 1u << n;
  const bool down = impl_->function_keys & bit;
  impl_->function_keys &= ~bit;
  return down;
}

PadInput Display::pad() const { return impl_->input; }

}  // namespace ballas::host
