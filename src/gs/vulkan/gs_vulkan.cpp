// SPDX-License-Identifier: GPL-3.0-or-later
#include "gs/vulkan/gs_vulkan.h"

#include <vulkan/vulkan.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace ballas::gs {

namespace {

const uint32_t kDrawSpv[] =
#include "gs_draw.spv.inc"
    ;
const uint32_t kUploadSpv[] =
#include "gs_upload.spv.inc"
    ;
const uint32_t kCopySpv[] =
#include "gs_copy.spv.inc"
    ;
const uint32_t kClutSpv[] =
#include "gs_clut.spv.inc"
    ;

constexpr uint32_t bits(uint64_t v, int lo, int n) { return uint32_t((v >> lo) & ((1ull << n) - 1)); }

constexpr uint32_t kMaxRunPrims = 4096;           // matches kMaxPrims in gs_draw.comp
constexpr size_t kFlushPrims = 1u << 17;          // flush early past this many primitives
constexpr size_t kFlushWords = 16u << 20;         // ... or this many upload words
constexpr VkDeviceSize kVramSize = Memory::kSize;
constexpr VkDeviceSize kShadowSize = 2 * kVramSize;  // a word per 16-bit pixel
constexpr VkDeviceSize kReadbackSize = kVramSize + kShadowSize;

// Push constants of each pipeline (see the shaders).
struct DrawParams { int32_t origin_x, origin_y; uint32_t first, count; };
struct UploadParams { uint32_t dbp, dbw, dpsm, dsax, dsay, rrw, first, count, offset; };
struct CopyParams {
  uint32_t sbp, sbw, spsm, ssax, ssay, dbp, dbw, dpsm, dsax, dsay, rrw, rrh, pass;
};
struct ClutParams { uint32_t tex0_lo, tex0_hi, texclut; };

struct Cmd {
  enum Kind { kDraw, kUpload, kCopy, kClut, kSnapshot } kind;
  DrawParams draw{};
  uint32_t groups_x = 0, groups_y = 0;
  UploadParams upload{};
  CopyParams copy{};
  ClutParams clut{};
};

// Half-open range of 256-byte blocks.
struct BlockRange {
  uint32_t lo = 0, hi = 0;
  bool empty() const { return lo >= hi; }
  bool overlaps(const BlockRange& o) const { return !empty() && !o.empty() && lo < o.hi && o.lo < hi; }
  void add(const BlockRange& o) {
    if (o.empty()) return;
    if (empty()) *this = o;
    else { lo = std::min(lo, o.lo); hi = std::max(hi, o.hi); }
  }
};

// Blocks touched by rows 0..height-1 of a buffer (conservative).
BlockRange buffer_blocks(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t width, uint32_t height) {
  uint32_t pw = 64, ph = 32;
  switch (psm) {
    case kPsmCt16: case kPsmCt16S: case kPsmZ16: case kPsmZ16S: ph = 64; break;
    case kPsmT8: pw = 128; ph = 64; break;
    case kPsmT4: pw = 128; ph = 128; break;
    default: break;
  }
  const uint32_t stride = std::max<uint32_t>(1, (psm == kPsmT8 || psm == kPsmT4) ? bw / 2 : bw);
  const uint32_t cols = std::max(stride, (width + pw - 1) / pw);
  const uint32_t rows = (height + ph - 1) / ph;
  return {bp, bp + rows * cols * 32};
}

}  // namespace

struct VulkanBackend::Impl {
  VkInstance instance = VK_NULL_HANDLE;
  VkPhysicalDevice gpu = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  uint32_t queue_family = 0;
  VkQueue queue = VK_NULL_HANDLE;
  VkCommandPool pool = VK_NULL_HANDLE;

  struct Buffer {
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkDeviceSize size = 0;
    void* ptr = nullptr;
  };
  // Bindings: 0 vram, 1 prims, 2 states, 3 upload data, 4 clut, 5 temp,
  // 6 full-colour shadow of 16-bit frame buffers (see Backend::shadow16).
  Buffer vram, clut, temp, shadow;
  std::vector<uint32_t> shadow_cpu = std::vector<uint32_t>(kShadowSize / 4);

  // Submissions alternate between slots, so the CPU records the next batch
  // while the GPU runs the last one. Each slot owns the inputs its batch reads.
  struct Slot {
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    Buffer prims, states, data, readback;
    bool busy = false;
    bool readback_pending = false;  // holds a copy sync_late has yet to return
  };
  static constexpr int kSlots = 2;
  Slot slots[kSlots];
  int cur = 0;
  VkCommandBuffer cmd = VK_NULL_HANDLE;  // the one being recorded

  VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
  VkDescriptorPool desc_pool = VK_NULL_HANDLE;
  VkPipelineLayout layout = VK_NULL_HANDLE;
  VkPipeline draw_pipe = VK_NULL_HANDLE, upload_pipe = VK_NULL_HANDLE, copy_pipe = VK_NULL_HANDLE,
             clut_pipe = VK_NULL_HANDLE;

  // Work recorded since the last flush.
  std::vector<DrawPrim> prims;
  std::vector<DrawState> states;
  std::vector<uint32_t> data;
  std::vector<Cmd> cmds;

  // The open draw run.
  bool run_open = false;
  uint32_t run_frame = 0, run_zbuf = 0;
  int32_t run_minx = 0, run_miny = 0, run_maxx = 0, run_maxy = 0;
  uint32_t run_first = 0;
  BlockRange run_target, run_textures;

  ~Impl() { destroy(); }

  uint32_t find_memory(uint32_t type_bits, VkMemoryPropertyFlags props) const {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(gpu, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
      if ((type_bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & props) == props) return i;
    return UINT32_MAX;
  }

  bool make_buffer(Buffer& b, VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags props) {
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = size;
    bci.usage = usage;
    if (vkCreateBuffer(device, &bci, nullptr, &b.buf) != VK_SUCCESS) return false;
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(device, b.buf, &req);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = find_memory(req.memoryTypeBits, props);
    if (mai.memoryTypeIndex == UINT32_MAX) return false;
    if (vkAllocateMemory(device, &mai, nullptr, &b.mem) != VK_SUCCESS) return false;
    vkBindBufferMemory(device, b.buf, b.mem, 0);
    b.size = size;
    if (props & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) vkMapMemory(device, b.mem, 0, size, 0, &b.ptr);
    return true;
  }

  void free_buffer(Buffer& b) {
    if (!device) return;
    if (b.buf) vkDestroyBuffer(device, b.buf, nullptr);
    if (b.mem) vkFreeMemory(device, b.mem, nullptr);
    b = Buffer{};
  }

  // Host-visible input buffer of at least `size` bytes.
  // The slot must be idle: its descriptor set is updated.
  bool ensure_input(Slot& s, Buffer& b, VkDeviceSize size, uint32_t binding) {
    if (b.buf && b.size >= size) return true;
    free_buffer(b);
    size = std::max<VkDeviceSize>(size + size / 2, 64 * 1024);
    if (!make_buffer(b, size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
      return false;
    bind(s.set, binding, b);
    return true;
  }

  void bind(VkDescriptorSet set, uint32_t binding, const Buffer& b) {
    VkDescriptorBufferInfo info{b.buf, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = set;
    w.dstBinding = binding;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    w.pBufferInfo = &info;
    vkUpdateDescriptorSets(device, 1, &w, 0, nullptr);
  }

  VkPipeline make_pipeline(const uint32_t* code, size_t size) {
    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smci.codeSize = size;
    smci.pCode = code;
    VkShaderModule mod;
    if (vkCreateShaderModule(device, &smci, nullptr, &mod) != VK_SUCCESS) return VK_NULL_HANDLE;
    VkComputePipelineCreateInfo cpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module = mod;
    cpci.stage.pName = "main";
    cpci.layout = layout;
    VkPipeline p = VK_NULL_HANDLE;
    vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &cpci, nullptr, &p);
    vkDestroyShaderModule(device, mod, nullptr);
    return p;
  }

  bool init(std::string* error) {
    auto fail = [error](const char* what) {
      if (error) *error = what;
      return false;
    };
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "ProjectBallas GS";
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    const char* layer = "VK_LAYER_KHRONOS_validation";
    if (std::getenv("BALLAS_VK_VALIDATION")) {
      ici.enabledLayerCount = 1;
      ici.ppEnabledLayerNames = &layer;
    }
    if (vkCreateInstance(&ici, nullptr, &instance) != VK_SUCCESS) return fail("vkCreateInstance failed");

    uint32_t n = 0;
    vkEnumeratePhysicalDevices(instance, &n, nullptr);
    std::vector<VkPhysicalDevice> gpus(n);
    vkEnumeratePhysicalDevices(instance, &n, gpus.data());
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
        if (!(qs[i].queueFlags & VK_QUEUE_COMPUTE_BIT)) continue;
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(g, &props);
        const int score = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 2 : 1;
        if (score > best) {
          best = score;
          gpu = g;
          queue_family = i;
        }
        break;
      }
    }
    if (!gpu) return fail("no Vulkan device with compute, shaderInt64 and shaderFloat64");
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(gpu, &props);
    std::fprintf(stderr, "[gs] Vulkan renderer on %s\n", props.deviceName);

    const float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = queue_family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    VkPhysicalDeviceFeatures feats{};
    feats.shaderInt64 = VK_TRUE;
    feats.shaderFloat64 = VK_TRUE;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.pEnabledFeatures = &feats;
    if (vkCreateDevice(gpu, &dci, nullptr, &device) != VK_SUCCESS) return fail("vkCreateDevice failed");
    vkGetDeviceQueue(device, queue_family, 0, &queue);

    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = queue_family;
    if (vkCreateCommandPool(device, &cpci, nullptr, &pool) != VK_SUCCESS) return fail("vkCreateCommandPool failed");
    for (Slot& s : slots) {
      VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
      cbai.commandPool = pool;
      cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
      cbai.commandBufferCount = 1;
      vkAllocateCommandBuffers(device, &cbai, &s.cmd);
      VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
      vkCreateFence(device, &fci, nullptr, &s.fence);
    }

    // Descriptors and pipelines.
    VkDescriptorSetLayoutBinding binds[7];
    for (uint32_t i = 0; i < 7; ++i) {
      binds[i] = {};
      binds[i].binding = i;
      binds[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
      binds[i].descriptorCount = 1;
      binds[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dslci.bindingCount = 7;
    dslci.pBindings = binds;
    vkCreateDescriptorSetLayout(device, &dslci, nullptr, &set_layout);
    VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 7 * kSlots};
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.maxSets = kSlots;
    dpci.poolSizeCount = 1;
    dpci.pPoolSizes = &ps;
    vkCreateDescriptorPool(device, &dpci, nullptr, &desc_pool);
    for (Slot& s : slots) {
      VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
      dsai.descriptorPool = desc_pool;
      dsai.descriptorSetCount = 1;
      dsai.pSetLayouts = &set_layout;
      vkAllocateDescriptorSets(device, &dsai, &s.set);
    }

    VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, 64};
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &set_layout;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &pcr;
    vkCreatePipelineLayout(device, &plci, nullptr, &layout);
    draw_pipe = make_pipeline(kDrawSpv, sizeof kDrawSpv);
    upload_pipe = make_pipeline(kUploadSpv, sizeof kUploadSpv);
    copy_pipe = make_pipeline(kCopySpv, sizeof kCopySpv);
    clut_pipe = make_pipeline(kClutSpv, sizeof kClutSpv);
    if (!draw_pipe || !upload_pipe || !copy_pipe || !clut_pipe) return fail("compute pipeline creation failed");

    // Memory.
    const VkBufferUsageFlags storage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                       VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    if (!make_buffer(vram, kVramSize, storage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ||
        !make_buffer(temp, kVramSize, storage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ||
        !make_buffer(shadow, kShadowSize, storage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ||
        !make_buffer(clut, 512 * 4, storage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
      return fail("out of GPU memory");
    for (Slot& s : slots) {
      if (!make_buffer(s.readback, kReadbackSize, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                           VK_MEMORY_PROPERTY_HOST_CACHED_BIT) &&
          !make_buffer(s.readback, kReadbackSize, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
        return fail("out of host-visible memory");
    }
    for (Slot& s : slots) {
      bind(s.set, 0, vram);
      bind(s.set, 4, clut);
      bind(s.set, 5, temp);
      bind(s.set, 6, shadow);
      if (!ensure_input(s, s.prims, sizeof(DrawPrim), 1) || !ensure_input(s, s.states, sizeof(DrawState), 2) ||
          !ensure_input(s, s.data, 4, 3))
        return fail("out of host-visible memory");
    }

    // Local memory starts zeroed, like Memory.
    acquire();
    begin();
    vkCmdFillBuffer(cmd, vram.buf, 0, VK_WHOLE_SIZE, 0);
    vkCmdFillBuffer(cmd, clut.buf, 0, VK_WHOLE_SIZE, 0);
    vkCmdFillBuffer(cmd, shadow.buf, 0, VK_WHOLE_SIZE, 0);
    submit(true);
    return true;
  }

  void destroy() {
    if (device) {
      vkDeviceWaitIdle(device);
      for (Buffer* b : {&vram, &clut, &temp, &shadow}) free_buffer(*b);
      for (Slot& s : slots) {
        for (Buffer* b : {&s.prims, &s.states, &s.data, &s.readback}) free_buffer(*b);
        if (s.fence) vkDestroyFence(device, s.fence, nullptr);
      }
      for (VkPipeline p : {draw_pipe, upload_pipe, copy_pipe, clut_pipe})
        if (p) vkDestroyPipeline(device, p, nullptr);
      if (layout) vkDestroyPipelineLayout(device, layout, nullptr);
      if (desc_pool) vkDestroyDescriptorPool(device, desc_pool, nullptr);
      if (set_layout) vkDestroyDescriptorSetLayout(device, set_layout, nullptr);
      if (pool) vkDestroyCommandPool(device, pool, nullptr);
      vkDestroyDevice(device, nullptr);
      device = VK_NULL_HANDLE;
    }
    if (instance) vkDestroyInstance(instance, nullptr);
    instance = VK_NULL_HANDLE;
  }

  void wait(Slot& s) {
    if (!s.busy) return;
    vkWaitForFences(device, 1, &s.fence, VK_TRUE, UINT64_MAX);
    vkResetFences(device, 1, &s.fence);
    s.busy = false;
  }

  // Waits for the current slot's last batch, so its inputs can be rewritten.
  Slot& acquire() {
    Slot& s = slots[cur];
    wait(s);
    return s;
  }

  void begin() {
    cmd = slots[cur].cmd;
    vkResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &bi);
  }

  // Submits the current slot and moves to the next. Batches run in submission
  // order: each ends with a barrier that orders it before the next one.
  void submit(bool wait_done) {
    Slot& s = slots[cur];
    vkEndCommandBuffer(cmd);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    vkQueueSubmit(queue, 1, &si, s.fence);
    s.busy = true;
    if (wait_done) wait(s);
    cur = (cur + 1) % kSlots;
  }

  void end_barrier() {
    barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT |
                VK_ACCESS_TRANSFER_WRITE_BIT);
  }

  void barrier(VkPipelineStageFlags src, VkAccessFlags src_access, VkPipelineStageFlags dst, VkAccessFlags dst_access) {
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = src_access;
    mb.dstAccessMask = dst_access;
    vkCmdPipelineBarrier(cmd, src, dst, 0, 1, &mb, 0, nullptr, 0, nullptr);
  }
  void compute_barrier() {
    barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
  }

  // ---- recording -----------------------------------------------------------

  void close_run() {
    if (!run_open) return;
    run_open = false;
    Cmd c{Cmd::kDraw};
    c.draw = {run_minx, run_miny, run_first, uint32_t(prims.size()) - run_first};
    c.groups_x = uint32_t(run_maxx - run_minx) / 16 + 1;
    c.groups_y = uint32_t(run_maxy - run_miny) / 16 + 1;
    cmds.push_back(c);
  }

  void draw(const DrawState& state, DrawPrim p) {
    DrawState s = state;
    const uint32_t frame = uint32_t(s.frame), zbuf = uint32_t(s.zbuf);
    const uint32_t fbw = bits(s.frame, 16, 6);
    BlockRange target = buffer_blocks(bits(s.frame, 0, 9) * 32, fbw, bits(s.frame, 24, 6), 0, uint32_t(p.maxy) + 1);
    const bool ztest_or_write = bits(s.test, 16, 1) || !bits(s.zbuf, 32, 1);
    if (ztest_or_write)
      target.add(buffer_blocks(bits(s.zbuf, 0, 9) * 32, fbw, bits(s.zbuf, 24, 4) | 0x30, 0, uint32_t(p.maxy) + 1));
    BlockRange tex;
    if (s.flags & kFlagTme) {
      const uint32_t psm = bits(s.tex0, 20, 6);
      tex = buffer_blocks(bits(s.tex0, 0, 14), bits(s.tex0, 14, 6), psm, 1u << std::min(bits(s.tex0, 26, 4), 10u),
                          1u << std::min(bits(s.tex0, 30, 4), 10u));
    }

    // A primitive that samples its own target reads a snapshot taken just
    // before it. The run rule below gives it a run of its own.
    if (target.overlaps(tex)) {
      close_run();
      cmds.push_back(Cmd{Cmd::kSnapshot});
      s.flags |= kFlagSnapshot;
    }

    if (run_open) {
      BlockRange all_targets = run_target;
      all_targets.add(target);
      BlockRange all_textures = run_textures;
      all_textures.add(tex);
      const uint32_t count = uint32_t(prims.size()) - run_first;
      if (frame != run_frame || zbuf != run_zbuf || count >= kMaxRunPrims || all_targets.overlaps(all_textures))
        close_run();
    }
    if (!run_open) {
      run_open = true;
      run_frame = frame;
      run_zbuf = zbuf;
      run_first = uint32_t(prims.size());
      run_minx = p.minx; run_miny = p.miny; run_maxx = p.maxx; run_maxy = p.maxy;
      run_target = {};
      run_textures = {};
    }
    run_target.add(target);
    run_textures.add(tex);
    run_minx = std::min(run_minx, p.minx);
    run_miny = std::min(run_miny, p.miny);
    run_maxx = std::max(run_maxx, p.maxx);
    run_maxy = std::max(run_maxy, p.maxy);

    if (states.empty() || !(states.back() == s)) states.push_back(s);
    p.state = uint32_t(states.size() - 1);
    prims.push_back(p);
  }

  void upload(uint64_t bitbltbuf, uint64_t trxpos, uint64_t trxreg, uint32_t first, const std::vector<uint32_t>& px) {
    close_run();
    Cmd c{Cmd::kUpload};
    c.upload.dbp = bits(bitbltbuf, 32, 14);
    c.upload.dbw = bits(bitbltbuf, 48, 6);
    c.upload.dpsm = bits(bitbltbuf, 56, 6);
    c.upload.dsax = bits(trxpos, 32, 11);
    c.upload.dsay = bits(trxpos, 48, 11);
    c.upload.rrw = std::max(1u, bits(trxreg, 0, 12));
    c.upload.first = first;
    c.upload.count = uint32_t(px.size());
    c.upload.offset = uint32_t(data.size());
    data.insert(data.end(), px.begin(), px.end());
    c.groups_x = (c.upload.count + 63) / 64;
    cmds.push_back(c);
  }

  void copy_local(uint64_t bitbltbuf, uint64_t trxpos, uint64_t trxreg) {
    close_run();
    Cmd c{Cmd::kCopy};
    c.copy = {bits(bitbltbuf, 0, 14),  bits(bitbltbuf, 16, 6), bits(bitbltbuf, 24, 6), bits(trxpos, 0, 11),
              bits(trxpos, 16, 11),    bits(bitbltbuf, 32, 14), bits(bitbltbuf, 48, 6), bits(bitbltbuf, 56, 6),
              bits(trxpos, 32, 11),    bits(trxpos, 48, 11),   bits(trxreg, 0, 12),    bits(trxreg, 32, 12),
              0};
    if (!c.copy.rrw || !c.copy.rrh) return;
    c.groups_x = (c.copy.rrw + 15) / 16;
    c.groups_y = (c.copy.rrh + 15) / 16;
    cmds.push_back(c);
  }

  void load_clut(uint64_t tex0, uint64_t texclut) {
    close_run();
    Cmd c{Cmd::kClut};
    c.clut = {uint32_t(tex0), uint32_t(tex0 >> 32), uint32_t(texclut)};
    cmds.push_back(c);
  }

  bool needs_early_flush() const { return prims.size() >= kFlushPrims || data.size() >= kFlushWords; }

  // ---- execution -----------------------------------------------------------

  void take_readback(const Slot& s, Memory& mem) {
    std::memcpy(mem.data(), s.readback.ptr, kVramSize);
    std::memcpy(shadow_cpu.data(), static_cast<const uint8_t*>(s.readback.ptr) + kVramSize, kShadowSize);
  }

  // Runs everything recorded; with `mem`, also copies local memory into it.
  // With `late`, the copy is only started, and `mem` gets the one the last
  // late flush started instead. Returns whether `mem` was filled.
  bool flush(Memory* mem, bool late = false) {
    close_run();
    bool filled = false;
    if (late) {
      for (Slot& s : slots) {
        if (!s.readback_pending) continue;
        wait(s);
        take_readback(s, *mem);
        s.readback_pending = false;
        filled = true;
      }
    }
    if (cmds.empty() && !mem) return filled;
    Slot& s = acquire();
    if (!ensure_input(s, s.prims, std::max<size_t>(1, prims.size()) * sizeof(DrawPrim), 1) ||
        !ensure_input(s, s.states, std::max<size_t>(1, states.size()) * sizeof(DrawState), 2) ||
        !ensure_input(s, s.data, std::max<size_t>(1, data.size()) * 4, 3)) {
      std::fprintf(stderr, "[gs] out of host-visible memory, dropping %zu commands\n", cmds.size());
      cmds.clear();
      return filled;
    }
    if (!prims.empty()) std::memcpy(s.prims.ptr, prims.data(), prims.size() * sizeof(DrawPrim));
    if (!states.empty()) std::memcpy(s.states.ptr, states.data(), states.size() * sizeof(DrawState));
    if (!data.empty()) std::memcpy(s.data.ptr, data.data(), data.size() * 4);

    begin();
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &s.set, 0, nullptr);
    VkPipeline bound = VK_NULL_HANDLE;
    auto use = [&](VkPipeline p) {
      if (p != bound) vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, bound = p);
    };
    for (const Cmd& c : cmds) {
      switch (c.kind) {
        case Cmd::kDraw:
          use(draw_pipe);
          vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof c.draw, &c.draw);
          vkCmdDispatch(cmd, c.groups_x, c.groups_y, 1);
          break;
        case Cmd::kUpload:
          use(upload_pipe);
          vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof c.upload, &c.upload);
          vkCmdDispatch(cmd, c.groups_x, 1, 1);
          break;
        case Cmd::kCopy: {
          use(copy_pipe);
          CopyParams p = c.copy;
          vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p, &p);
          vkCmdDispatch(cmd, c.groups_x, c.groups_y, 1);
          compute_barrier();
          p.pass = 1;
          vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p, &p);
          vkCmdDispatch(cmd, c.groups_x, c.groups_y, 1);
          break;
        }
        case Cmd::kSnapshot: {
          barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT,
                  VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
          VkBufferCopy region{0, 0, kVramSize};
          vkCmdCopyBuffer(cmd, vram.buf, temp.buf, 1, &region);
          barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                  VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
          continue;
        }
        case Cmd::kClut:
          use(clut_pipe);
          vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof c.clut, &c.clut);
          vkCmdDispatch(cmd, 1, 1, 1);
          break;
      }
      compute_barrier();
    }
    if (mem) {
      barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
              VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
              VK_ACCESS_TRANSFER_READ_BIT);
      VkBufferCopy region{0, 0, kVramSize};
      vkCmdCopyBuffer(cmd, vram.buf, s.readback.buf, 1, &region);
      VkBufferCopy shadow_region{0, kVramSize, kShadowSize};
      vkCmdCopyBuffer(cmd, shadow.buf, s.readback.buf, 1, &shadow_region);
      barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_HOST_BIT,
              VK_ACCESS_HOST_READ_BIT);
    }
    end_barrier();
    submit(mem && !late);
    s.readback_pending = mem && late;
    if (mem && !late) {
      take_readback(s, *mem);
      filled = true;
    }
    prims.clear();
    states.clear();
    data.clear();
    cmds.clear();
    return filled;
  }
};

VulkanBackend::VulkanBackend(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
VulkanBackend::~VulkanBackend() = default;

std::unique_ptr<VulkanBackend> VulkanBackend::create(std::string* error) {
  auto impl = std::make_unique<Impl>();
  if (!impl->init(error)) return nullptr;
  return std::unique_ptr<VulkanBackend>(new VulkanBackend(std::move(impl)));
}

void VulkanBackend::draw(const DrawState& state, const DrawPrim& prim) {
  impl_->draw(state, prim);
  if (impl_->needs_early_flush()) impl_->flush(nullptr);
}

void VulkanBackend::upload(uint64_t bitbltbuf, uint64_t trxpos, uint64_t trxreg, uint32_t first,
                           const std::vector<uint32_t>& pixels) {
  impl_->upload(bitbltbuf, trxpos, trxreg, first, pixels);
  if (impl_->needs_early_flush()) impl_->flush(nullptr);
}

void VulkanBackend::copy_local(uint64_t bitbltbuf, uint64_t trxpos, uint64_t trxreg) {
  impl_->copy_local(bitbltbuf, trxpos, trxreg);
}

void VulkanBackend::load_clut(uint64_t tex0, uint64_t texclut) { impl_->load_clut(tex0, texclut); }

void VulkanBackend::sync(Memory& mem) { impl_->flush(&mem); }
const uint32_t* VulkanBackend::shadow16() const { return impl_->shadow_cpu.data(); }
bool VulkanBackend::sync_late(Memory& mem) { return impl_->flush(&mem, true); }

void VulkanBackend::load_memory(const Memory& mem) {
  Impl& m = *impl_;
  m.flush(nullptr);
  Impl::Slot& s = m.acquire();
  if (!m.ensure_input(s, s.data, Memory::kSize, 3)) return;
  std::memcpy(s.data.ptr, mem.data(), Memory::kSize);
  m.begin();
  VkBufferCopy region{0, 0, Memory::kSize};
  vkCmdCopyBuffer(m.cmd, s.data.buf, m.vram.buf, 1, &region);
  m.end_barrier();
  m.submit(true);
}

}  // namespace ballas::gs
