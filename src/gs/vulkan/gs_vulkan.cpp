// SPDX-License-Identifier: GPL-3.0-or-later
#include "gs/vulkan/gs_vulkan.h"

#include <vulkan/vulkan.h>

#include <algorithm>
#include <chrono>
#include <cmath>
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
const uint32_t kDisplaySpv[] =
#include "gs_display.spv.inc"
    ;
const uint32_t kInjectSpv[] =
#include "gs_inject.spv.inc"
    ;

constexpr uint32_t bits(uint64_t v, int lo, int n) { return uint32_t((v >> lo) & ((1ull << n) - 1)); }

constexpr uint32_t kMaxRunPrims = 4096;           // matches kMaxPrims in gs_draw.comp
constexpr size_t kFlushPrims = 1u << 17;          // flush early past this many primitives
constexpr size_t kFlushWords = 16u << 20;         // ... or this many upload words
constexpr VkDeviceSize kVramSize = Memory::kSize;
constexpr VkDeviceSize kStampSize = 2 * kVramSize;  // a word per slot (byte address / 2)
constexpr uint32_t kBindings = 12;
constexpr uint32_t kClutSlots = 4096;  // CLUT copies (a batch flushes before it wraps)

// Push constants of each pipeline (see the shaders).
struct DrawParams { int32_t origin_x, origin_y; uint32_t first, count, sx, sy, tile, zused, per; };
struct DisplayParams { uint32_t fbp, fbw, psm, dbx, dby, width, height, sx, sy, out_w, out_h, k, full; };
struct UploadParams { uint32_t dbp, dbw, dpsm, dsax, dsay, rrw, first, count, offset; };
struct CopyParams {
  uint32_t sbp, sbw, spsm, ssax, ssay, dbp, dbw, dpsm, dsax, dsay, rrw, rrh, pass;
};
struct ClutParams { uint32_t tex0_lo, tex0_hi, texclut, from, to; };
struct InjectParams { uint32_t fbp, fbw, fpsm, zbp, zpsm, width, height, lw, lh, offset, sx, sy, zmax, source; };

struct Cmd {
  enum Kind { kDraw, kUpload, kCopy, kClut, kSnapshot, kInject } kind;
  DrawParams draw{};
  uint32_t groups_x = 0, groups_y = 0;
  UploadParams upload{};
  CopyParams copy{};
  ClutParams clut{};
  InjectParams inject{};
  DisplayParams display{};
  uint32_t lo = 0, hi = 0;  // kSnapshot: blocks whose shadow is copied
  VkBuffer layer = VK_NULL_HANDLE;  // kInject: the layer on the device, or null (in the upload data)
};

// A few block ranges: the buffers a run draws into, or the textures it reads.
// One range spanning them all would also cover what lies between (such as
// a frame buffer between two textures) and end runs for nothing.
struct RangeSet {
  static constexpr size_t kMax = 16;  // past this, the two closest ranges merge
  std::vector<BlockRange> ranges;

  void clear() { ranges.clear(); }
  bool overlaps(const BlockRange& o) const {
    for (const BlockRange& r : ranges)
      if (r.overlaps(o)) return true;
    return false;
  }
  void add(BlockRange o) {
    if (o.empty()) return;
    for (size_t i = 0; i < ranges.size();) {
      if (ranges[i].lo <= o.hi && o.lo <= ranges[i].hi) {
        o.add(ranges[i]);
        ranges[i] = ranges.back();
        ranges.pop_back();
      } else {
        ++i;
      }
    }
    ranges.push_back(o);
    if (ranges.size() <= kMax) return;
    std::sort(ranges.begin(), ranges.end(), [](const BlockRange& a, const BlockRange& b) { return a.lo < b.lo; });
    size_t best = 0;
    for (size_t i = 1; i + 1 < ranges.size(); ++i)
      if (ranges[i + 1].lo - ranges[i].hi < ranges[best + 1].lo - ranges[best].hi) best = i;
    ranges[best].add(ranges[best + 1]);
    ranges.erase(ranges.begin() + std::ptrdiff_t(best) + 1);
  }
};

}  // namespace

struct VulkanBackend::Impl {
  std::shared_ptr<gpu::VulkanDevice> dev;  // may be shared with the high-level renderer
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
  // Bindings: 0 vram, 1 prims, 2 states, 3 upload data, 4 clut, 5 temp
  // (also the memory snapshot), 6 stamps and 7 sub-samples of the
  // high-resolution shadow (gs_hires.glsl), 8 and 9 their snapshot, 10 the
  // displayed image, 11 a layer to merge that another renderer left on the
  // device (bound per flush).
  Buffer vram, clut, temp, stamps, hires, stamps_snap, hires_snap, disp;
  uint32_t sx = 1, sy = 1;  // sub-samples per pixel along x and y
  uint32_t aa = 1;          // of which this many per output pixel along each axis
  VkDeviceSize hires_size() const { return kStampSize * sx * sy; }

  // Submissions alternate between slots, so the CPU records the next batch
  // while the GPU runs the last one. Each slot owns the inputs its batch reads.
  struct Slot {
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    Buffer prims, states, data, readback, shown;
    bool busy = false;
    bool display_pending = false;  // `shown` holds an image a late display has yet to return
    int shown_w = 0, shown_h = 0;
  };
  static constexpr int kSlots = 2;
  // BALLAS_GS_TIMING=1: GPU time of every batch (two timestamps per slot),
  // printed about once a second of host time.
  VkQueryPool timing = VK_NULL_HANDLE;
  double ns_per_tick = 1.0, gpu_ns = 0;
  uint64_t batches = 0, timed_runs = 0, timed_prims = 0, timed_groups = 0;
  std::chrono::steady_clock::time_point timing_since = std::chrono::steady_clock::now();
  Slot slots[kSlots];
  int cur = 0;
  VkCommandBuffer cmd = VK_NULL_HANDLE;  // the one being recorded

  VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
  VkDescriptorPool desc_pool = VK_NULL_HANDLE;
  VkPipelineLayout layout = VK_NULL_HANDLE;
  VkPipeline draw_pipe = VK_NULL_HANDLE, upload_pipe = VK_NULL_HANDLE, copy_pipe = VK_NULL_HANDLE,
             clut_pipe = VK_NULL_HANDLE, display_pipe = VK_NULL_HANDLE, inject_pipe = VK_NULL_HANDLE;

  // Work recorded since the last flush.
  std::vector<DrawPrim> prims;
  std::vector<DrawState> states;
  std::vector<uint32_t> data;
  std::vector<Cmd> cmds;

  // The open draw run.
  bool run_open = false;
  uint32_t run_frame = 0, run_zbuf = 0;
  bool run_zused = false;
  uint32_t clut_slot = 0;   // CLUT copy that primitives recorded now read
  uint32_t clut_loads = 0;  // loads recorded since the last flush
  int32_t run_minx = 0, run_miny = 0, run_maxx = 0, run_maxy = 0;
  uint32_t run_first = 0;
  RangeSet run_targets, run_textures;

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

  // Host-visible buffer the GPU copies results into (cached where possible).
  bool make_readback(Buffer& b, VkDeviceSize size) {
    const VkBufferUsageFlags usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    return make_buffer(b, size, usage,
                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                           VK_MEMORY_PROPERTY_HOST_CACHED_BIT) ||
           make_buffer(b, size, usage, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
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

  bool init(const VulkanBackend::Options& opts, std::string* error) {
    auto fail = [error](const char* what) {
      if (error) *error = what;
      return false;
    };
    dev = opts.device ? opts.device : gpu::VulkanDevice::create(error);
    if (!dev) return false;
    instance = dev->instance();
    gpu = dev->gpu();
    device = dev->device();
    queue = dev->queue();
    queue_family = dev->queue_family();
    const VkPhysicalDeviceProperties& props = dev->properties();
    std::fprintf(stderr, "[gs] Vulkan renderer on %s\n", props.deviceName);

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

    if (std::getenv("BALLAS_GS_TIMING")) {
      VkQueryPoolCreateInfo qpci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
      qpci.queryType = VK_QUERY_TYPE_TIMESTAMP;
      qpci.queryCount = 2 * kSlots;
      vkCreateQueryPool(device, &qpci, nullptr, &timing);
      ns_per_tick = props.limits.timestampPeriod;
    }

    // Descriptors and pipelines.
    VulkanBackend::samples(opts, sx, sy);
    aa = std::clamp(opts.aa, 1u, 2u);
    VkDescriptorSetLayoutBinding binds[kBindings];
    for (uint32_t i = 0; i < kBindings; ++i) {
      binds[i] = {};
      binds[i].binding = i;
      binds[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
      binds[i].descriptorCount = 1;
      binds[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dslci.bindingCount = kBindings;
    dslci.pBindings = binds;
    vkCreateDescriptorSetLayout(device, &dslci, nullptr, &set_layout);
    VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kBindings * kSlots};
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
    display_pipe = make_pipeline(kDisplaySpv, sizeof kDisplaySpv);
    inject_pipe = make_pipeline(kInjectSpv, sizeof kInjectSpv);
    if (!draw_pipe || !upload_pipe || !copy_pipe || !clut_pipe || !display_pipe || !inject_pipe)
      return fail("compute pipeline creation failed");

    // Memory.
    const VkBufferUsageFlags storage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                       VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    if (!make_buffer(vram, kVramSize, storage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ||
        !make_buffer(temp, kVramSize, storage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ||
        !make_buffer(stamps, kStampSize, storage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ||
        !make_buffer(hires, hires_size(), storage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ||
        !make_buffer(stamps_snap, kStampSize, storage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ||
        !make_buffer(hires_snap, hires_size(), storage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ||
        !make_buffer(disp, 4, storage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ||
        !make_buffer(clut, kClutSlots * 512 * 4, storage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
      return fail("out of GPU memory");
    for (Slot& s : slots) {
      if (!make_readback(s.readback, kVramSize)) return fail("out of host-visible memory");
    }
    for (Slot& s : slots) {
      bind(s.set, 0, vram);
      bind(s.set, 4, clut);
      bind(s.set, 5, temp);
      bind(s.set, 6, stamps);
      bind(s.set, 7, hires);
      bind(s.set, 8, stamps_snap);
      bind(s.set, 9, hires_snap);
      bind(s.set, 10, disp);
      bind(s.set, 11, temp);  // until a layer is merged
      if (!ensure_input(s, s.prims, sizeof(DrawPrim), 1) || !ensure_input(s, s.states, sizeof(DrawState), 2) ||
          !ensure_input(s, s.data, 4, 3))
        return fail("out of host-visible memory");
    }

    // Local memory starts zeroed, like Memory.
    acquire();
    begin();
    vkCmdFillBuffer(cmd, vram.buf, 0, VK_WHOLE_SIZE, 0);
    vkCmdFillBuffer(cmd, clut.buf, 0, VK_WHOLE_SIZE, 0);
    vkCmdFillBuffer(cmd, stamps.buf, 0, VK_WHOLE_SIZE, 0);
    submit(true);
    return true;
  }

  void destroy() {
    if (device) {
      vkDeviceWaitIdle(device);
      for (Buffer* b : {&vram, &clut, &temp, &stamps, &hires, &stamps_snap, &hires_snap, &disp}) free_buffer(*b);
      for (Slot& s : slots) {
        for (Buffer* b : {&s.prims, &s.states, &s.data, &s.readback, &s.shown}) free_buffer(*b);
        if (s.fence) vkDestroyFence(device, s.fence, nullptr);
      }
      for (VkPipeline p : {draw_pipe, upload_pipe, copy_pipe, clut_pipe, display_pipe, inject_pipe})
        if (p) vkDestroyPipeline(device, p, nullptr);
      if (layout) vkDestroyPipelineLayout(device, layout, nullptr);
      if (desc_pool) vkDestroyDescriptorPool(device, desc_pool, nullptr);
      if (set_layout) vkDestroyDescriptorSetLayout(device, set_layout, nullptr);
      if (pool) vkDestroyCommandPool(device, pool, nullptr);
      if (timing) vkDestroyQueryPool(device, timing, nullptr);
      device = VK_NULL_HANDLE;
    }
    instance = VK_NULL_HANDLE;
    dev.reset();
  }

  void wait(Slot& s) {
    if (!s.busy) return;
    vkWaitForFences(device, 1, &s.fence, VK_TRUE, UINT64_MAX);
    vkResetFences(device, 1, &s.fence);
    s.busy = false;
    if (timing) {
      uint64_t t[2] = {};
      const uint32_t first = uint32_t(&s - slots) * 2;
      if (vkGetQueryPoolResults(device, timing, first, 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
        gpu_ns += double(t[1] - t[0]) * ns_per_tick;
      ++batches;
      const auto now = std::chrono::steady_clock::now();
      const double host_s = std::chrono::duration<double>(now - timing_since).count();
      if (host_s >= 1.0) {
        std::fprintf(stderr, "[gs] GPU busy %.0f ms per s of host time, %llu batches, %llu runs, %llu prims, %llu groups\n",
                     gpu_ns / 1e6 / host_s, (unsigned long long)batches, (unsigned long long)timed_runs,
                     (unsigned long long)timed_prims, (unsigned long long)timed_groups);
        gpu_ns = 0;
        batches = timed_runs = timed_prims = timed_groups = 0;
        timing_since = now;
      }
    }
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
    if (timing) {
      const uint32_t first = uint32_t(cur) * 2;
      vkCmdResetQueryPool(cmd, timing, first, 2);
      vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, timing, first);
    }
  }

  // Submits the current slot and moves to the next. Batches run in submission
  // order: each ends with a barrier that orders it before the next one.
  void submit(bool wait_done) {
    Slot& s = slots[cur];
    if (timing) vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, timing, uint32_t(cur) * 2 + 1);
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
    // Above scale 1, sub-samples of the pixel up and left of a primitive's
    // first one can be inside it.
    const int32_t grow = sx * sy > 1 ? 1 : 0;
    const int32_t ox = run_minx - grow, oy = run_miny - grow;
    // At scale 1 a 32-bit frame is its own shadow; 16-bit frames keep their
    // full colour in it.
    const uint32_t fpsm = bits(run_frame, 24, 6);
    const bool shadow = sx * sy > 1 || fpsm == kPsmCt16 || fpsm == kPsmCt16S || fpsm == kPsmZ16 || fpsm == kPsmZ16S;
    const uint32_t per = shadow ? sx * sy + 1 : 1;
    // The largest square tile whose invocations fit a workgroup.
    uint32_t t = 1;
    while ((t + 1) * (t + 1) * per <= 256) ++t;
    c.draw = {ox, oy, run_first, uint32_t(prims.size()) - run_first, sx, sy, t, run_zused ? 1u : 0u, per};
    c.groups_x = uint32_t(run_maxx - ox) / t + 1;
    c.groups_y = uint32_t(run_maxy - oy) / t + 1;
    cmds.push_back(c);
  }

  void draw(const DrawState& state, DrawPrim p) {
    DrawState s = state;
    const uint32_t frame = uint32_t(s.frame), zbuf = uint32_t(s.zbuf);
    const uint32_t fbw = bits(s.frame, 16, 6);
    const BlockRange fb = buffer_blocks(bits(s.frame, 0, 9) * 32, fbw, bits(s.frame, 24, 6), 0, uint32_t(p.maxy) + 1);
    const bool ztest_or_write = bits(s.test, 16, 1) || !bits(s.zbuf, 32, 1);
    BlockRange zb;
    if (ztest_or_write)
      zb = buffer_blocks(bits(s.zbuf, 0, 9) * 32, fbw, bits(s.zbuf, 24, 4) | 0x30, 0, uint32_t(p.maxy) + 1);
    BlockRange tex;
    if (s.flags & kFlagTme) {
      const uint32_t psm = bits(s.tex0, 20, 6);
      tex = buffer_blocks(bits(s.tex0, 0, 14), bits(s.tex0, 14, 6), psm, 1u << std::min(bits(s.tex0, 26, 4), 10u),
                          1u << std::min(bits(s.tex0, 30, 4), 10u));
    }

    // A primitive that samples its own target reads a snapshot taken just
    // before it. The run rule below gives it a run of its own.
    if (fb.overlaps(tex) || zb.overlaps(tex)) {
      close_run();
      Cmd c{Cmd::kSnapshot};
      c.lo = std::min<uint32_t>(tex.lo, kVramSize / 256);
      c.hi = std::min<uint32_t>(tex.hi, kVramSize / 256);
      cmds.push_back(c);
      s.flags |= kFlagSnapshot;
    }

    if (run_open) {
      // Primitives of a run are drawn in parallel tiles, so none may read
      // what another one writes.
      const uint32_t count = uint32_t(prims.size()) - run_first;
      const bool snap = s.flags & kFlagSnapshot;
      if (frame != run_frame || zbuf != run_zbuf || count >= kMaxRunPrims || (!snap && run_targets.overlaps(tex)) ||
          run_textures.overlaps(fb) || run_textures.overlaps(zb))
        close_run();
    }
    if (!run_open) {
      run_open = true;
      run_frame = frame;
      run_zbuf = zbuf;
      run_first = uint32_t(prims.size());
      run_minx = p.minx; run_miny = p.miny; run_maxx = p.maxx; run_maxy = p.maxy;
      run_targets.clear();
      run_textures.clear();
      run_zused = false;
    }
    run_zused = run_zused || ztest_or_write;
    run_targets.add(fb);
    run_targets.add(zb);
    // A primitive that reads a snapshot reads nothing the run writes.
    if (!(s.flags & kFlagSnapshot)) run_textures.add(tex);
    run_minx = std::min(run_minx, p.minx);
    run_miny = std::min(run_miny, p.miny);
    run_maxx = std::max(run_maxx, p.maxx);
    run_maxy = std::max(run_maxy, p.maxy);

    s.clut_slot = clut_slot;
    if (states.empty() || !(states.back() == s)) states.push_back(s);
    p.state = uint32_t(states.size() - 1);
    prims.push_back(p);
  }

  // Transfers and CLUT loads are recorded ahead of the open run when they
  // touch nothing it draws or reads: they then run before it, and the run
  // stays open. Splitting runs at every texture upload and palette change
  // left most runs a few primitives long.
  void upload(uint64_t bitbltbuf, uint64_t trxpos, uint64_t trxreg, uint32_t first, const std::vector<uint32_t>& px) {
    const BlockRange dst = buffer_blocks(bits(bitbltbuf, 32, 14), bits(bitbltbuf, 48, 6), bits(bitbltbuf, 56, 6),
                                         bits(trxpos, 32, 11) + bits(trxreg, 0, 12),
                                         bits(trxpos, 48, 11) + bits(trxreg, 32, 12));
    if (run_targets.overlaps(dst) || run_textures.overlaps(dst)) close_run();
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
    // The palette: a CSM1 one fits in a page; CSM2 reads a row of a buffer.
    const uint32_t cbp = bits(tex0, 37, 14);
    const BlockRange src = bits(tex0, 55, 1) ? buffer_blocks(cbp, bits(texclut, 0, 6), kPsmCt16, 0,
                                                             bits(texclut, 12, 10) + 1)
                                             : BlockRange{cbp, cbp + 32};
    if (run_targets.overlaps(src)) close_run();
    Cmd c{Cmd::kClut};
    const uint32_t to = (clut_slot + 1) % kClutSlots;
    c.clut = {uint32_t(tex0), uint32_t(tex0 >> 32), uint32_t(texclut), clut_slot, to};
    clut_slot = to;
    ++clut_loads;
    cmds.push_back(c);
  }

  void inject(uint64_t frame, uint64_t zbuf, uint32_t width, uint32_t height, const Layer& layer) {
    const uint32_t fpsm = bits(frame, 24, 6), zpsm = bits(zbuf, 24, 4) | 0x30;
    if (!(fpsm == kPsmCt32 || fpsm == kPsmCt24) || !(zpsm == kPsmZ32 || zpsm == kPsmZ24)) return;
    width = std::min(width, 2048u);
    height = std::min(height, 2048u);
    if (!width || !height) return;
    close_run();
    Cmd c{Cmd::kInject};
    c.inject = {bits(frame, 0, 9) * 32, bits(frame, 16, 6), fpsm, bits(zbuf, 0, 9) * 32, zpsm, width, height,
                layer.width, layer.height, 0, sx, sy, zpsm == kPsmZ24 ? 0xFFFFFFu : 0xFFFFFFFFu, 0};
    const size_t n = size_t(layer.width) * layer.height;
    if (layer.device_buffer) {
      c.layer = reinterpret_cast<VkBuffer>(layer.device_buffer);
      c.inject.source = 1;
    } else {
      if (!layer.rgba || !layer.depth) return;
      c.inject.offset = uint32_t(data.size());
      data.insert(data.end(), layer.rgba, layer.rgba + n);
      data.insert(data.end(), layer.depth, layer.depth + n);
    }
    c.groups_x = (width + 15) / 16;
    c.groups_y = (height + 15) / 16;
    cmds.push_back(c);
  }

  bool needs_early_flush() const {
    return prims.size() >= kFlushPrims || data.size() >= kFlushWords || clut_loads >= kClutSlots - 1;
  }

  // ---- execution -----------------------------------------------------------

  // Image the display shader is to build at the end of the next flush.
  struct DisplayRequest {
    DisplayParams params{};
    bool on = false;
  };

  // Records building the image of `f` and copying it to the current slot.
  // The slot must be idle. Returns false when out of memory.
  bool record_display(Slot& s, const DisplayFrame& f, bool full, DisplayRequest& req, bool on_device) {
    // aa sub-samples a pixel along each axis are averaged into one.
    req.params = {f.fbp, f.fbw, f.psm, f.dbx, f.dby, uint32_t(f.width), uint32_t(f.height), sx, sy,
                  (uint32_t(f.width) * sx + aa - 1) / aa, uint32_t(f.height) * sy / aa, aa, full ? 1u : 0u};
    const VkDeviceSize bytes = VkDeviceSize(req.params.out_w) * req.params.out_h * 4;
    if (disp.size < bytes) {
      // The display buffer is bound in every slot's set: grow it when idle.
      for (Slot& o : slots) wait(o);
      free_buffer(disp);
      if (!make_buffer(disp, bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                       VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
        return false;
      for (Slot& o : slots) bind(o.set, 10, disp);
    }
    if (!on_device && s.shown.size < bytes) {
      free_buffer(s.shown);
      if (!make_readback(s.shown, bytes)) return false;
    }
    req.on = true;
    return true;
  }

  static void take_display(const Slot& s, std::vector<uint32_t>& rgba, int& width, int& height) {
    width = s.shown_w;
    height = s.shown_h;
    rgba.resize(size_t(width) * size_t(height));
    std::memcpy(rgba.data(), s.shown.ptr, rgba.size() * 4);
  }

  // Runs everything recorded. With `mem`, also copies local memory into it.
  // With `frame`, also builds the displayed image of it: with `late` it is
  // only started, and `rgba` gets the image the last late flush started
  // instead (returns whether there was one); otherwise `rgba` gets this one.
  // With `on_device`, the image is only built, in `disp`, for later work on
  // the queue to read (nothing is copied back or waited for).
  bool flush(Memory* mem, const DisplayFrame* frame = nullptr, bool full = true, bool late = false,
             std::vector<uint32_t>* rgba = nullptr, int* width = nullptr, int* height = nullptr,
             bool on_device = false) {
    close_run();
    bool shown = false;
    if (late) {
      for (Slot& s : slots) {
        if (!s.display_pending) continue;
        wait(s);
        take_display(s, *rgba, *width, *height);
        s.display_pending = false;
        shown = true;
      }
    }
    if (cmds.empty() && !mem && !frame) return shown;
    Slot& s = acquire();
    if (!ensure_input(s, s.prims, std::max<size_t>(1, prims.size()) * sizeof(DrawPrim), 1) ||
        !ensure_input(s, s.states, std::max<size_t>(1, states.size()) * sizeof(DrawState), 2) ||
        !ensure_input(s, s.data, std::max<size_t>(1, data.size()) * 4, 3)) {
      std::fprintf(stderr, "[gs] out of host-visible memory, dropping %zu commands\n", cmds.size());
      cmds.clear();
      return shown;
    }
    DisplayRequest req;
    if (frame && !record_display(s, *frame, full, req, on_device))
      std::fprintf(stderr, "[gs] out of memory for a %dx%d display image\n", frame->width, frame->height);
    // A layer on the device is bound for this batch (inject() ends the batch
    // after one, so each batch has at most one).
    for (const Cmd& c : cmds)
      if (c.kind == Cmd::kInject && c.layer) {
        VkDescriptorBufferInfo info{c.layer, 0, VK_WHOLE_SIZE};
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = s.set;
        w.dstBinding = 11;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w.pBufferInfo = &info;
        vkUpdateDescriptorSets(device, 1, &w, 0, nullptr);
        break;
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
          if (timing) {
            ++timed_runs;
            timed_prims += c.draw.count;
            timed_groups += uint64_t(c.groups_x) * c.groups_y;
          }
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
          // Only the blocks the texture can read.
          if (c.hi > c.lo) {
            VkBufferCopy region{VkDeviceSize(c.lo) * 256, VkDeviceSize(c.lo) * 256, VkDeviceSize(c.hi - c.lo) * 256};
            vkCmdCopyBuffer(cmd, vram.buf, temp.buf, 1, &region);
            // The shadow of the blocks the texture can read: 128 slots a block.
            const VkDeviceSize first = VkDeviceSize(c.lo) * 128, count = VkDeviceSize(c.hi - c.lo) * 128;
            VkBufferCopy st{first * 4, first * 4, count * 4};
            vkCmdCopyBuffer(cmd, stamps.buf, stamps_snap.buf, 1, &st);
            const VkDeviceSize nn = VkDeviceSize(sx) * sy;
            VkBufferCopy hr{first * nn * 4, first * nn * 4, count * nn * 4};
            vkCmdCopyBuffer(cmd, hires.buf, hires_snap.buf, 1, &hr);
          }
          barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                  VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
          continue;
        }
        case Cmd::kInject:
          use(inject_pipe);
          vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof c.inject, &c.inject);
          vkCmdDispatch(cmd, c.groups_x, c.groups_y, 1);
          break;
        case Cmd::kClut:
          use(clut_pipe);
          vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof c.clut, &c.clut);
          vkCmdDispatch(cmd, 1, 1, 1);
          break;
      }
      compute_barrier();
    }
    if (req.on) {
      use(display_pipe);
      vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof req.params, &req.params);
      vkCmdDispatch(cmd, (req.params.out_w + 15) / 16, (req.params.out_h + 15) / 16, 1);
      if (!on_device) {
        barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_TRANSFER_READ_BIT);
        VkBufferCopy region{0, 0, VkDeviceSize(req.params.out_w) * req.params.out_h * 4};
        vkCmdCopyBuffer(cmd, disp.buf, s.shown.buf, 1, &region);
      }
      s.shown_w = int(req.params.out_w);
      s.shown_h = int(req.params.out_h);
    }
    if (mem) {
      barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
              VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
              VK_ACCESS_TRANSFER_READ_BIT);
      VkBufferCopy region{0, 0, kVramSize};
      vkCmdCopyBuffer(cmd, vram.buf, s.readback.buf, 1, &region);
    }
    if (mem || (req.on && !on_device))
      barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_HOST_BIT,
              VK_ACCESS_HOST_READ_BIT);
    end_barrier();
    const bool wait_now = mem || (req.on && !late && !on_device);
    submit(wait_now);
    s.display_pending = req.on && late && !on_device;
    if (mem) std::memcpy(mem->data(), s.readback.ptr, kVramSize);
    if (req.on && on_device) {
      *width = s.shown_w;
      *height = s.shown_h;
      shown = true;
    } else if (req.on && !late) {
      take_display(s, *rgba, *width, *height);
      shown = true;
    }
    prims.clear();
    states.clear();
    data.clear();
    cmds.clear();
    clut_loads = 0;
    return shown;
  }
};

VulkanBackend::VulkanBackend(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
VulkanBackend::~VulkanBackend() = default;

std::unique_ptr<VulkanBackend> VulkanBackend::create(const Options& options, std::string* error) {
  auto impl = std::make_unique<Impl>();
  if (!impl->init(options, error)) return nullptr;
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

void VulkanBackend::inject(uint64_t frame, uint64_t zbuf, uint32_t width, uint32_t height, const Layer& layer) {
  impl_->inject(frame, zbuf, width, height, layer);
  // A layer on the device is submitted at once: its renderer may write the
  // buffer again for the next frame, and work it submits after this sees the
  // merge done (queue order).
  if (layer.device_buffer || impl_->needs_early_flush()) impl_->flush(nullptr);
}

void VulkanBackend::copy_local(uint64_t bitbltbuf, uint64_t trxpos, uint64_t trxreg) {
  impl_->copy_local(bitbltbuf, trxpos, trxreg);
}

void VulkanBackend::load_clut(uint64_t tex0, uint64_t texclut) {
  impl_->load_clut(tex0, texclut);
  if (impl_->needs_early_flush()) impl_->flush(nullptr);
}

void VulkanBackend::sync(Memory& mem) { impl_->flush(&mem); }

bool VulkanBackend::display(const DisplayRegs& regs, bool full_colour, bool late, std::vector<uint32_t>& rgba,
                            int& width, int& height) {
  DisplayFrame f;
  const bool on = display_frame(regs, f);
  // Late: the image the previous call started, even when nothing is shown now.
  return impl_->flush(nullptr, on ? &f : nullptr, full_colour, late, &rgba, &width, &height);
}

bool VulkanBackend::display_on_device(const DisplayRegs& regs, bool full_colour, uint64_t& buffer, int& width,
                                      int& height) {
  DisplayFrame f;
  if (!display_frame(regs, f)) return false;
  if (!impl_->flush(nullptr, &f, full_colour, false, nullptr, &width, &height, true)) return false;
  buffer = uint64_t(impl_->disp.buf);
  return buffer != 0;
}

int VulkanBackend::scale() const { return int(impl_->sy / impl_->aa); }

void VulkanBackend::samples(const Options& o, uint32_t& x, uint32_t& y) {
  y = std::clamp(o.scale, 1u, 4u) * std::clamp(o.aa, 1u, 2u);
  const float h = std::isfinite(o.horizontal) ? std::clamp(o.horizontal, 1.0f, 2.0f) : 1.0f;
  x = std::max<uint32_t>(y, uint32_t(std::lround(float(y) * h)));
  // The shadow holds x * y words a slot (and a snapshot of it): no more than
  // at 4x with anti-aliasing.
  while (x > y && x * y > kMaxSamples) --x;
}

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
