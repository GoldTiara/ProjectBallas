// SPDX-License-Identifier: GPL-3.0-or-later
#include "gs/vulkan/gs_vulkan.h"

#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <map>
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
const uint32_t kSnapshotSpv[] =
#include "gs_snapshot.spv.inc"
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
  uint32_t lo = 0, hi = 0;  // kSnapshot: its block numbers in the upload data (offset, count)
  VkBuffer layer = VK_NULL_HANDLE;  // kInject: the layer on the device, or null (in the upload data)
  VkPipeline pipe = VK_NULL_HANDLE;  // kDraw: a specialised shader, or null for the general one
};

// Blocks of local memory, one bit each: exact where block ranges are too
// coarse (strips of a full-screen effect that share a snapshot write and
// read the same pages, but not the same blocks).
struct BlockMask {
  std::array<uint64_t, kVramSize / 256 / 64> w{};
  void clear() { w.fill(0); }
  void set(uint32_t b) { w[(b >> 6) % w.size()] |= 1ull << (b & 63); }
  bool test(uint32_t b) const { return (w[(b >> 6) % w.size()] >> (b & 63)) & 1; }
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
  uint32_t aa = 1;          // samples per output pixel along each axis the display takes
  uint32_t out_scale = 1;   // the displayed image's height as a multiple of the PS2's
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
  // GPU time of every batch (two timestamps per slot), for the performance
  // overlay; BALLAS_GS_TIMING=1 also prints it about once a second of host time.
  VkQueryPool timing = VK_NULL_HANDLE;
  bool timing_print = false;
  double ns_per_tick = 1.0, gpu_ns = 0, gpu_ns_total = 0;
  double fence_wait_ns = 0;  // the CPU waiting for batches to finish
  uint64_t batches = 0, timed_runs = 0, timed_prims = 0, timed_groups = 0;
  std::chrono::steady_clock::time_point timing_since = std::chrono::steady_clock::now();
  Slot slots[kSlots];
  // BALLAS_GS_TIMING=2 also times every command (a timestamp after each),
  // and prints the time by kind and the costliest draws.
  static constexpr uint32_t kCmdQ = 8192;
  VkQueryPool cmd_timing = VK_NULL_HANDLE;
  struct Rec { int kind; uint32_t groups, prims, per; };
  std::vector<Rec> recs[kSlots];
  double kind_ns[8] = {}; uint64_t snap_n = 0, snap_blocks = 0; std::vector<std::pair<double, Rec>> top;
  int cur = 0;
  VkCommandBuffer cmd = VK_NULL_HANDLE;  // the one being recorded

  VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
  VkDescriptorPool desc_pool = VK_NULL_HANDLE;
  VkPipelineLayout layout = VK_NULL_HANDLE;
  // gs_draw specialised for runs without fog, mipmaps or depth (kSprites),
  // whether they hold triangles, and their frame and texture formats, made
  // on first use: see close_run.
  std::map<uint32_t, VkPipeline> sprite_pipes;
  VkPipeline fill_pipe = VK_NULL_HANDLE;  // gs_draw with kFill: see close_run
  VkPipeline sprite_pipe(uint32_t fpsm, uint32_t tpsm, bool tris, bool sprites = true) {
    const uint32_t key = uint32_t(sprites) << 17 | uint32_t(tris) << 16 | fpsm << 8 | tpsm;
    auto it = sprite_pipes.find(key);
    if (it != sprite_pipes.end()) return it->second;
    struct {
      VkBool32 sprites;
      uint32_t fpsm, tpsm;
      VkBool32 tris;
    } data{sprites ? VK_TRUE : VK_FALSE, fpsm, tpsm, tris ? VK_TRUE : VK_FALSE};
    const VkSpecializationMapEntry entries[4] = {{0, 0, 4}, {1, 4, 4}, {2, 8, 4}, {3, 12, 4}};
    const VkSpecializationInfo spec{4, entries, sizeof data, &data};
    // Null when it fails: the general shader draws the run then.
    return sprite_pipes[key] = make_pipeline(kDrawSpv, sizeof kDrawSpv, &spec);
  }
  VkPipeline draw_pipe = VK_NULL_HANDLE, upload_pipe = VK_NULL_HANDLE, copy_pipe = VK_NULL_HANDLE,
             clut_pipe = VK_NULL_HANDLE, display_pipe = VK_NULL_HANDLE, inject_pipe = VK_NULL_HANDLE,
             snapshot_pipe = VK_NULL_HANDLE;

  // Work recorded since the last flush.
  std::vector<DrawPrim> prims;
  std::vector<DrawState> states;
  std::vector<uint32_t> data;
  std::vector<Cmd> cmds;

  // The open draw run.
  bool run_open = false;
  uint32_t run_frame = 0, run_zbuf = 0;
  bool run_zused = false;
  bool run_sprites = true;  // sprites and triangles without fog, mipmaps or depth (the fast shader draws it)
  bool run_tris = false;    // ... of which some are triangles
  // Every primitive fills whole pixels with one colour and depth that do
  // not depend on what is under them, so all sub-samples of a pixel come
  // out equal.
  bool run_uniform = true;
  uint32_t run_tex_psm = kNoTexPsm;  // the texture format of its textured primitives, kMixedPsm when several
  static constexpr uint32_t kNoTexPsm = 0xFE, kMixedPsm = 0xFF;
  uint32_t clut_slot = 0;   // CLUT copy that primitives recorded now read
  uint32_t clut_loads = 0;  // loads recorded since the last flush
  int32_t run_minx = 0, run_miny = 0, run_maxx = 0, run_maxy = 0;
  uint32_t run_first = 0;
  // What the open run writes, reads as textures, and depth it only tests
  // (read, so transfers must wait for it, but not a hazard for textures).
  RangeSet run_targets, run_textures, run_depth;
  std::vector<BlockRange> tex_ranges;   // the blocks the primitive being added reads
  // When the open run started with a snapshot: that command, and the blocks
  // the run draws into.
  static constexpr size_t kNoSnapshot = ~size_t(0);
  size_t run_snapshot = kNoSnapshot;
  BlockMask run_written;
  BlockMask snap_mask;  // the blocks the last snapshot copies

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

  VkPipeline make_pipeline(const uint32_t* code, size_t size, const VkSpecializationInfo* spec = nullptr) {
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
    cpci.stage.pSpecializationInfo = spec;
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

    if (props.limits.timestampComputeAndGraphics) {
      VkQueryPoolCreateInfo qpci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
      qpci.queryType = VK_QUERY_TYPE_TIMESTAMP;
      qpci.queryCount = 2 * kSlots;
      vkCreateQueryPool(device, &qpci, nullptr, &timing);
      ns_per_tick = props.limits.timestampPeriod;
      timing_print = std::getenv("BALLAS_GS_TIMING") != nullptr;
      if (timing_print && std::atoi(std::getenv("BALLAS_GS_TIMING")) == 2) {
        qpci.queryCount = kCmdQ * kSlots;
        vkCreateQueryPool(device, &qpci, nullptr, &cmd_timing);
      }
    }

    // Descriptors and pipelines.
    VulkanBackend::samples(opts, sx, sy);
    out_scale = std::clamp(opts.scale, 1u, 4u);
    aa = sy > out_scale ? 2 : 1;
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
    {
      const VkBool32 on = VK_TRUE;
      const VkSpecializationMapEntry entry{4, 0, sizeof on};
      const VkSpecializationInfo spec{1, &entry, sizeof on, &on};
      fill_pipe = make_pipeline(kDrawSpv, sizeof kDrawSpv, &spec);  // optional: see close_run
    }
    upload_pipe = make_pipeline(kUploadSpv, sizeof kUploadSpv);
    copy_pipe = make_pipeline(kCopySpv, sizeof kCopySpv);
    clut_pipe = make_pipeline(kClutSpv, sizeof kClutSpv);
    display_pipe = make_pipeline(kDisplaySpv, sizeof kDisplaySpv);
    inject_pipe = make_pipeline(kInjectSpv, sizeof kInjectSpv);
    snapshot_pipe = make_pipeline(kSnapshotSpv, sizeof kSnapshotSpv);
    if (!draw_pipe || !upload_pipe || !copy_pipe || !clut_pipe || !display_pipe || !inject_pipe || !snapshot_pipe)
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
      for (VkPipeline p : {draw_pipe, fill_pipe, upload_pipe, copy_pipe, clut_pipe, display_pipe, inject_pipe, snapshot_pipe})
        if (p) vkDestroyPipeline(device, p, nullptr);
      for (auto& [key, p] : sprite_pipes)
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
    const auto wait_from = std::chrono::steady_clock::now();
    vkWaitForFences(device, 1, &s.fence, VK_TRUE, UINT64_MAX);
    fence_wait_ns += std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - wait_from).count();
    vkResetFences(device, 1, &s.fence);
    s.busy = false;
    if (timing) {
      uint64_t t[2] = {};
      const uint32_t first = uint32_t(&s - slots) * 2;
      if (vkGetQueryPoolResults(device, timing, first, 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
        gpu_ns += double(t[1] - t[0]) * ns_per_tick;
        gpu_ns_total += double(t[1] - t[0]) * ns_per_tick;
      }
      const int si = int(&s - slots);
      if (cmd_timing && !recs[si].empty()) {
        std::vector<uint64_t> q(recs[si].size() + 1);
        if (vkGetQueryPoolResults(device, cmd_timing, si * kCmdQ, uint32_t(q.size()), q.size() * 8, q.data(), 8,
                                  VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
          for (size_t i = 0; i < recs[si].size(); ++i) {
            const double ns = double(q[i + 1] - q[i]) * ns_per_tick;
            kind_ns[recs[si][i].kind] += ns;
            if (recs[si][i].kind == 0) top.push_back({ns, recs[si][i]});
            if (recs[si][i].kind == 4) ++snap_n, snap_blocks += recs[si][i].groups;
          }
        recs[si].clear();
      }
      ++batches;
      const auto now = std::chrono::steady_clock::now();
      const double host_s = std::chrono::duration<double>(now - timing_since).count();
      if (!timing_print) {
        gpu_ns = 0;
      } else if (host_s >= 1.0) {
        std::fprintf(stderr, "[gs] GPU busy %.0f ms per s of host time, %llu batches, %llu runs, %llu prims, %llu groups\n",
                     gpu_ns / 1e6 / host_s, (unsigned long long)batches, (unsigned long long)timed_runs,
                     (unsigned long long)timed_prims, (unsigned long long)timed_groups);
        if (cmd_timing) {
          std::fprintf(stderr, "[gs] ms/s: draw %.0f upload %.0f copy %.0f clut %.0f snap %.0f inject %.0f display %.0f\n",
                       kind_ns[0] / 1e6 / host_s, kind_ns[1] / 1e6 / host_s, kind_ns[2] / 1e6 / host_s,
                       kind_ns[3] / 1e6 / host_s, kind_ns[4] / 1e6 / host_s, kind_ns[5] / 1e6 / host_s,
                       kind_ns[6] / 1e6 / host_s);
          std::sort(top.begin(), top.end(), [](auto& a, auto& b) { return a.first > b.first; });
          std::map<uint32_t, std::pair<double, int>> by_groups;
          for (size_t i = 0; i < top.size() && i < 6; ++i)
            std::fprintf(stderr, "[gs]   draw %.2f ms: %u groups, %u prims, per %u\n", top[i].first / 1e6,
                         top[i].second.groups, top[i].second.prims, top[i].second.per);
          for (auto& t : top) {
            auto& e = by_groups[t.second.groups < 64 ? 64 : t.second.groups < 1024 ? 1024 : t.second.groups < 8192 ? 8192 : 0];
            e.first += t.first;
            ++e.second;
          }
          for (auto& [k, v] : by_groups)
            std::fprintf(stderr, "[gs]   draws of %s groups: %d, %.0f ms/s\n",
                         k == 64 ? "under 64" : k == 1024 ? "64-1023" : k == 8192 ? "1024-8191" : "8192+", v.second,
                         v.first / 1e6 / host_s);
          std::fprintf(stderr, "[gs]   %llu snapshots, %llu blocks\n", (unsigned long long)snap_n, (unsigned long long)snap_blocks);
          snap_n = snap_blocks = 0;
          top.clear();
          for (double& k : kind_ns) k = 0;
        }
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
    // A run that fills whole pixels with one value gives every sub-sample
    // the pixel's value: it draws the pixels alone and marks their shadows
    // stale, so they read as the pixel (gs_hires.glsl).
    const bool uniform = shadow && sx * sy > 1 && run_uniform && fill_pipe;
    const uint32_t per = shadow && !uniform ? sx * sy + 1 : 1;
    // The largest square tile whose invocations fit a workgroup.
    // Of the tiles whose invocations fit a workgroup, the one that leaves
    // the fewest idle (at 21 a pixel, 4x3 uses 252 of 256 where 3x3 used
    // 189), the squarer of equals.
    uint32_t tw = 1, th = 1;
    for (uint32_t h = 1; h * per <= 256; ++h)
      for (uint32_t w = h; w <= h + 1 && w * h * per <= 256; ++w)
        if (w * h > tw * th) tw = w, th = h;
    c.draw = {ox, oy, run_first, uint32_t(prims.size()) - run_first, sx, sy, tw | th << 16, run_zused ? 1u : 0u, per};
    c.groups_x = uint32_t(run_maxx - ox) / tw + 1;
    c.groups_y = uint32_t(run_maxy - oy) / th + 1;
    if (uniform) c.pipe = fill_pipe;
    else if (run_sprites) c.pipe = sprite_pipe(fpsm, run_tex_psm == kNoTexPsm ? kMixedPsm : run_tex_psm, run_tris);
    // Large runs drawn at every sub-sample (the full-screen effects) also
    // get the general shader specialised for their formats.
    else if (per > 1 && uint64_t(c.groups_x) * c.groups_y >= 1024)
      c.pipe = sprite_pipe(fpsm, run_tex_psm == kNoTexPsm ? kMixedPsm : run_tex_psm, true, false);
    cmds.push_back(c);
  }

  // Texels one axis of a texture is read at, as up to two intervals (repeat
  // can wrap).
  struct Span {
    int32_t a[2], b[2];
    int n;
  };
  // The texels a textured primitive can read: its coordinates are
  // interpolated inside the hull of the vertices' (perspective included, q
  // being positive; a sprite divides by its second vertex's q), the filter
  // reads floor(u - 0.5) and the next texel (nearest floor(u), inside that),
  // and the wrap modes map the result into the texture. Sprites sample their
  // ends exactly; triangles get a little slack for rounding. False when that
  // cannot be bounded (mipmapping, a non-positive q).
  static bool texture_texels(const DrawState& s, const DrawPrim& p, Span& us, Span& vs) {
    const uint64_t t1 = s.tex1;
    const uint32_t mmin = bits(t1, 6, 3);
    if (mmin >= 2 && mmin <= 5 && bits(t1, 2, 3) != 0) return false;
    const uint32_t w = 1u << std::min(bits(s.tex0, 26, 4), 10u), h = 1u << std::min(bits(s.tex0, 30, 4), 10u);
    const bool sprite = p.type == DrawPrim::kSprite;
    const int nv = p.type == DrawPrim::kTriangle ? 3 : sprite ? 2 : 1;
    float u0 = 0, u1 = 0, v0 = 0, v1 = 0;
    for (int i = 0; i < nv; ++i) {
      float u, v;
      if (s.flags & kFlagFst) {
        u = p.v[i].u;
        v = p.v[i].v;
      } else {
        const float q = sprite ? p.v[1].q : p.v[i].q;
        if (!(q > 0.0f)) return false;
        u = p.v[i].s / q * float(w);
        v = p.v[i].t / q * float(h);
      }
      if (!std::isfinite(u) || !std::isfinite(v) || std::fabs(u) > 1e6f || std::fabs(v) > 1e6f) return false;
      if (i == 0 || u < u0) u0 = u;
      if (i == 0 || u > u1) u1 = u;
      if (i == 0 || v < v0) v0 = v;
      if (i == 0 || v > v1) v1 = v;
    }
    const float slack = sprite && (s.flags & kFlagFst) ? 0.0f : 1.0f / 32;
    auto span = [slack](float lo, float hi, uint32_t size, uint32_t mode, uint32_t mn, uint32_t mx) {
      Span sp{{0, 0}, {0, 0}, 1};
      int32_t a = int32_t(std::floor(lo - 0.5f - slack)), b = int32_t(std::floor(hi - 0.5f + slack)) + 1;
      const int32_t n = int32_t(size);
      switch (mode) {
        case 0:  // repeat
          if (b - a + 1 >= n) {
            a = 0, b = n - 1;
          } else {
            a &= n - 1;
            b &= n - 1;
            if (a > b) {
              sp.a[1] = 0, sp.b[1] = b, sp.n = 2;
              b = n - 1;
            }
          }
          break;
        case 1:
          a = std::clamp(a, 0, n - 1);
          b = std::clamp(b, 0, n - 1);
          break;
        case 2:  // region clamp: monotonic, so the ends map to the ends
          a = std::clamp(a, int32_t(mn), int32_t(std::max(mn, mx)));
          b = std::clamp(b, int32_t(mn), int32_t(std::max(mn, mx)));
          break;
        default:  // region repeat: (x & mn) | mx
          a = int32_t(mx);
          b = int32_t(mn | mx);
          break;
      }
      sp.a[0] = a, sp.b[0] = b;
      return sp;
    };
    us = span(u0, u1, w, bits(s.clamp, 0, 2), bits(s.clamp, 4, 10), bits(s.clamp, 14, 10));
    vs = span(v0, v1, h, bits(s.clamp, 2, 2), bits(s.clamp, 24, 10), bits(s.clamp, 34, 10));
    return true;
  }

  // The blocks of those texels, page by page (block ranges, sorted and
  // merged). Full-screen effects draw strips that read their own frame; each
  // strip then copies a few pages for its snapshot instead of the whole
  // buffer.
  static bool texture_pages(const DrawState& s, const Span& us, const Span& vs, std::vector<BlockRange>& out) {
    const uint32_t psm = bits(s.tex0, 20, 6), bp = bits(s.tex0, 0, 14), bw = bits(s.tex0, 14, 6);
    uint32_t pw = 64, ph = 32, stride = bw;
    switch (psm) {
      case kPsmCt16: case kPsmCt16S: case kPsmZ16: case kPsmZ16S: ph = 64; break;
      case kPsmT8: pw = 128; ph = 64; stride = bw >> 1; break;
      case kPsmT4: pw = 128; ph = 128; stride = bw >> 1; break;
      default: break;
    }
    // Block addresses wrap around memory, as the shaders' do.
    constexpr uint32_t kBlocks = kVramSize / 256;
    out.clear();
    for (int vi = 0; vi < vs.n; ++vi)
      for (uint32_t r = uint32_t(vs.a[vi]) / ph; r <= uint32_t(vs.b[vi]) / ph; ++r)
        for (int ui = 0; ui < us.n; ++ui) {
          const uint32_t c0 = uint32_t(us.a[ui]) / pw, c1 = uint32_t(us.b[ui]) / pw;
          const uint32_t lo = (bp + (r * stride + c0) * 32) % kBlocks, len = (c1 - c0 + 1) * 32;
          if (lo + len <= kBlocks) {
            out.push_back({lo, lo + len});
          } else {
            out.push_back({lo, kBlocks});
            out.push_back({0, lo + len - kBlocks});
          }
        }
    if (out.empty() || out.size() > 256) return false;
    std::sort(out.begin(), out.end(), [](const BlockRange& x, const BlockRange& y) { return x.lo < y.lo; });
    size_t k = 0;
    for (size_t i = 1; i < out.size(); ++i) {
      if (out[i].lo <= out[k].hi) out[k].hi = std::max(out[k].hi, out[i].hi);
      else out[++k] = out[i];
    }
    out.resize(k + 1);
    return true;
  }

  // Calls f(block) for every block under texels [x0, x1] x [y0, y1] of a
  // buffer, false when that is more than `limit` blocks.
  template <typename F>
  static bool for_blocks(uint32_t psm, uint32_t bp, uint32_t bw, int32_t x0, int32_t x1, int32_t y0, int32_t y1,
                         uint32_t limit, F&& f) {
    uint32_t bwid = 8, bhgt = 8;
    switch (psm) {
      case kPsmCt16: case kPsmCt16S: case kPsmZ16: case kPsmZ16S: bwid = 16; break;
      case kPsmT8: bwid = 16; bhgt = 16; break;
      case kPsmT4: bwid = 32; bhgt = 16; break;
      default: break;
    }
    x0 = std::max(x0, 0), y0 = std::max(y0, 0);
    x1 = std::min(x1, 2047), y1 = std::min(y1, 2047);
    if (x0 > x1 || y0 > y1) return true;
    const uint32_t bx0 = uint32_t(x0) / bwid, bx1 = uint32_t(x1) / bwid, by0 = uint32_t(y0) / bhgt, by1 = uint32_t(y1) / bhgt;
    if ((bx1 - bx0 + 1) * (by1 - by0 + 1) > limit) return false;
    for (uint32_t by = by0; by <= by1; ++by)
      for (uint32_t bx = bx0; bx <= bx1; ++bx) {
        const uint32_t x = bx * bwid, y = by * bhgt;
        uint32_t block;
        switch (psm) {
          case kPsmCt16: case kPsmCt16S: case kPsmZ16: case kPsmZ16S: block = Memory::addr16(bp, bw, x, y, psm) >> 8; break;
          case kPsmT8: block = Memory::addr8(bp, bw, x, y) >> 8; break;
          case kPsmT4: block = Memory::nibble4(bp, bw, x, y) >> 9; break;
          case kPsmZ32: case kPsmZ24: block = Memory::addr32(bp, bw, x, y, psm) >> 8; break;
          default: block = Memory::addr32(bp, bw, x, y) >> 8; break;
        }
        f(block);
      }
    return true;
  }
  // Marks the blocks a primitive draws into (its pixels, and the row and
  // column before them whose sub-samples it can reach).
  void mark_writes(const DrawState& s, const DrawPrim& p, BlockMask& m) {
    const int32_t g = sx * sy > 1 ? 1 : 0;
    const uint32_t fbw = bits(s.frame, 16, 6);
    for_blocks(bits(s.frame, 24, 6), bits(s.frame, 0, 9) * 32, fbw, p.minx - g, p.maxx, p.miny - g, p.maxy, ~0u,
               [&](uint32_t b) { m.set(b); });
    if (!bits(s.zbuf, 32, 1))
      for_blocks(bits(s.zbuf, 24, 4) | 0x30, bits(s.zbuf, 0, 9) * 32, fbw, p.minx - g, p.maxx, p.miny - g, p.maxy,
                 ~0u, [&](uint32_t b) { m.set(b); });
  }
  // Whether the texels of spans us, vs miss every block of m (false when
  // there are too many to check).
  static bool texels_miss(const DrawState& s, const Span& us, const Span& vs, const BlockMask& m) {
    bool miss = true;
    for (int vi = 0; vi < vs.n && miss; ++vi)
      for (int ui = 0; ui < us.n && miss; ++ui)
        if (!for_blocks(bits(s.tex0, 20, 6), bits(s.tex0, 0, 14), bits(s.tex0, 14, 6), us.a[ui], us.b[ui], vs.a[vi],
                        vs.b[vi], 4096, [&](uint32_t b) { miss = miss && !m.test(b); }))
          return false;
    return miss;
  }

  void open_run(uint32_t frame, uint32_t zbuf, const DrawPrim& p) {
    run_open = true;
    run_frame = frame;
    run_zbuf = zbuf;
    run_first = uint32_t(prims.size());
    run_minx = p.minx; run_miny = p.miny; run_maxx = p.maxx; run_maxy = p.maxy;
    run_targets.clear();
    run_textures.clear();
    run_depth.clear();
    run_zused = false;
    run_sprites = true;
    run_tris = false;
    run_uniform = true;
    run_tex_psm = kNoTexPsm;
    run_snapshot = kNoSnapshot;
  }

  // What a primitive writes, as far as its registers tell. alpha: its
  // alpha test passes everywhere (1), fails everywhere (0) or depends on
  // the pixel (-1), as an untextured sprite's colour is constant.
  struct Writes {
    int alpha;
    bool colour, colour_full;  // may write colour; all of its bits
    bool depth;                // may write depth
  };
  static Writes writes(const DrawState& s, const DrawPrim& p) {
    Writes w{1, false, false, false};
    uint32_t keep = 0;  // bits of colour an alpha failure keeps (when the failure lets colour through)
    if (bits(s.test, 0, 1)) {
      const uint32_t atst = bits(s.test, 1, 3), aref = bits(s.test, 4, 8);
      if (atst == 0) {
        w.alpha = 0;
      } else if (atst != 1) {
        if (p.type != DrawPrim::kSprite || (s.flags & kFlagTme)) {
          w.alpha = -1;
        } else {
          const uint32_t a = p.v[1].rgba >> 24;
          w.alpha = (atst == 2 && a < aref) || (atst == 3 && a <= aref) || (atst == 4 && a == aref) ||
                    (atst == 5 && a >= aref) || (atst == 6 && a > aref) || (atst == 7 && a != aref);
        }
      }
    }
    const uint32_t afail = bits(s.test, 12, 2);  // 0 keep, 1 frame only, 2 depth only, 3 colour without alpha
    const bool fail_colour = afail == 1 || afail == 3, fail_depth = afail == 2;
    if (afail == 3) keep = 0xFF000000u;
    const bool cpass = w.alpha != 0, cfail = w.alpha != 1;
    const uint32_t fpsm = bits(s.frame, 24, 6);
    const bool f24 = fpsm == kPsmCt24 || fpsm == kPsmZ24;
    const uint32_t used = f24 ? 0xFFFFFFu : 0xFFFFFFFFu;
    const uint32_t fbmsk = uint32_t(s.frame >> 32) & used;
    w.colour = fbmsk != used && (cpass || (cfail && fail_colour));
    w.colour_full = fbmsk == 0 && !(cfail && (keep & used));
    w.depth = !bits(s.zbuf, 32, 1) && (cpass || (cfail && fail_depth));
    return w;
  }

  void draw(const DrawState& state, DrawPrim p) {
    // One that can write nothing is left out (a full-screen pass of these,
    // with its frame masked and its alpha test failing, costs as much as
    // any other).
    const Writes w = writes(state, p);
    if (!w.colour && !w.depth) return;
    DrawState s = state;
    // Whether it fills whole pixels with one value (see run_uniform).
    bool uniform;
    {
      const uint32_t fpsm = bits(s.frame, 24, 6);
      const bool f16 = fpsm == kPsmCt16 || fpsm == kPsmCt16S || fpsm == kPsmZ16 || fpsm == kPsmZ16S;
      const bool ztest = bits(s.test, 16, 1) && bits(s.test, 17, 2) != 1;
      auto aligned = [](int32_t c) { return (c & 15) == 0; };
      uniform = p.type == DrawPrim::kSprite && !(s.flags & (kFlagTme | kFlagAbe | kFlagFge)) && !ztest &&
                !bits(s.test, 14, 1) && w.alpha >= 0 && aligned(p.v[0].x) && aligned(p.v[0].y) &&
                aligned(p.v[1].x) && aligned(p.v[1].y) &&
                // A partly masked write keeps the rest of the sub-samples; a
                // 16-bit frame's keep more colour than the pixel.
                (!w.colour || (w.colour_full && !f16));
    }
    // A run of fills is drawn without sub-samples: one that is not a fill
    // starts another (the game's depth clears end with a triangle).
    if (run_open && run_uniform && !uniform && sx * sy > 1) close_run();
    const uint32_t frame = uint32_t(s.frame), zbuf = uint32_t(s.zbuf);
    const uint32_t fbw = bits(s.frame, 16, 6);
    const BlockRange fb = buffer_blocks(bits(s.frame, 0, 9) * 32, fbw, bits(s.frame, 24, 6), 0, uint32_t(p.maxy) + 1);
    const bool ztest_or_write = bits(s.test, 16, 1) || !bits(s.zbuf, 32, 1);
    BlockRange zb;
    if (ztest_or_write)
      zb = buffer_blocks(bits(s.zbuf, 0, 9) * 32, fbw, bits(s.zbuf, 24, 4) | 0x30, 0, uint32_t(p.maxy) + 1);
    const BlockRange zw = bits(s.zbuf, 32, 1) ? BlockRange{} : zb;  // the depth it writes
    // The blocks the texture can be read from: the pages under the texels
    // the primitive's coordinates reach when they can be bounded, else the
    // whole texture.
    tex_ranges.clear();
    Span us{}, vs{};
    bool bounded = false;  // us, vs hold the texels it reads
    if (s.flags & kFlagTme) {
      bounded = texture_texels(s, p, us, vs) && texture_pages(s, us, vs, tex_ranges);
      if (!bounded)
        tex_ranges.assign(1, buffer_blocks(bits(s.tex0, 0, 14), bits(s.tex0, 14, 6), bits(s.tex0, 20, 6),
                                           1u << std::min(bits(s.tex0, 26, 4), 10u),
                                           1u << std::min(bits(s.tex0, 30, 4), 10u)));
    }
    auto reads = [&](const BlockRange& target) {
      for (const BlockRange& r : tex_ranges)
        if (r.overlaps(target)) return true;
      return false;
    };
    auto reads_any = [&](const RangeSet& targets) {
      for (const BlockRange& r : tex_ranges)
        if (targets.overlaps(r)) return true;
      return false;
    };

    // A primitive that samples its own target reads a snapshot taken just
    // before it. A depth buffer it only tests is read, not written, so it
    // needs none. It joins the open run when that run started with a
    // snapshot, nothing was recorded since, and none of the blocks it reads
    // has been drawn by the run: its pages are then added to that snapshot,
    // which still holds them as they are now. Otherwise it starts a run of
    // its own.
    if (reads(fb) || reads(zw)) {
      const bool join = run_open && run_snapshot == cmds.size() - 1 && bounded && frame == run_frame &&
                        zbuf == run_zbuf && uint32_t(prims.size()) - run_first < kMaxRunPrims &&
                        !run_textures.overlaps(fb) && !run_textures.overlaps(zw) && texels_miss(s, us, vs, run_written);
      if (!join) {
        close_run();
        Cmd c{Cmd::kSnapshot};
        c.lo = uint32_t(data.size());
        cmds.push_back(c);
        snap_mask.clear();
      }
      // The blocks it reads (the snapshot's are the last thing in the data,
      // since nothing was recorded after it), each once.
      Cmd& c = cmds[join ? run_snapshot : cmds.size() - 1];
      auto add = [&](uint32_t b) {
        b %= kVramSize / 256;
        if (snap_mask.test(b)) return;
        snap_mask.set(b);
        data.push_back(b);
      };
      bool listed = bounded;
      for (int vi = 0; vi < vs.n && listed; ++vi)
        for (int ui = 0; ui < us.n && listed; ++ui)
          listed = for_blocks(bits(s.tex0, 20, 6), bits(s.tex0, 0, 14), bits(s.tex0, 14, 6), us.a[ui], us.b[ui],
                              vs.a[vi], vs.b[vi], kVramSize / 256, add);
      if (!listed)
        for (const BlockRange& r : tex_ranges)
          for (uint32_t b = r.lo; b < std::min<uint32_t>(r.hi, r.lo + kVramSize / 256); ++b) add(b);
      c.hi = uint32_t(data.size()) - c.lo;
      s.flags |= kFlagSnapshot;
      if (!join) {
        open_run(frame, zbuf, p);
        run_snapshot = cmds.size() - 1;
        run_written.clear();
      }
    }

    if (run_open) {
      // Primitives of a run are drawn in parallel tiles, so none may read
      // what another one writes.
      const uint32_t count = uint32_t(prims.size()) - run_first;
      const bool snap = s.flags & kFlagSnapshot;
      if (frame != run_frame || zbuf != run_zbuf || count >= kMaxRunPrims || (!snap && reads_any(run_targets)) ||
          run_textures.overlaps(fb) || run_textures.overlaps(zw))
        close_run();
    }
    if (!run_open) open_run(frame, zbuf, p);
    if (run_snapshot != kNoSnapshot) mark_writes(s, p, run_written);
    run_zused = run_zused || ztest_or_write;
    {
      const uint32_t mmin = bits(s.tex1, 6, 3);
      // Depth always passing and masked does nothing (the GS wants ZTE on).
      const bool no_depth = bits(s.zbuf, 32, 1) && (!bits(s.test, 16, 1) || bits(s.test, 17, 2) == 1);
      run_tris = run_tris || p.type == DrawPrim::kTriangle;
      run_uniform = run_uniform && uniform;
      run_sprites = run_sprites && p.type != DrawPrim::kPoint && no_depth && !(s.flags & kFlagFge) &&
                    !((s.flags & kFlagTme) && mmin >= 2 && mmin <= 5);
      if (s.flags & kFlagTme) {
        const uint32_t tpsm = bits(s.tex0, 20, 6);
        run_tex_psm = run_tex_psm == kNoTexPsm || run_tex_psm == tpsm ? tpsm : kMixedPsm;
      }
    }
    run_targets.add(fb);
    run_targets.add(zw);
    if (zw.empty()) run_depth.add(zb);
    // A primitive that reads a snapshot reads nothing the run writes.
    if (!(s.flags & kFlagSnapshot))
      for (const BlockRange& r : tex_ranges) run_textures.add(r);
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
    if (run_targets.overlaps(dst) || run_textures.overlaps(dst) || run_depth.overlaps(dst)) close_run();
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
    // Shown at out_scale (wider by sx / sy), each output pixel averaging aa
    // by aa sub-samples spread over it.
    req.params = {f.fbp, f.fbw, f.psm, f.dbx, f.dby, uint32_t(f.width), uint32_t(f.height), sx, sy,
                  (uint32_t(f.width) * sx * out_scale + sy - 1) / sy, uint32_t(f.height) * out_scale, aa,
                  full ? 1u : 0u};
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
    const uint32_t qbase = uint32_t(cur) * kCmdQ;
    if (cmd_timing) {
      vkCmdResetQueryPool(cmd, cmd_timing, qbase, kCmdQ);
      vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, cmd_timing, qbase);
    }
    auto stamp = [&](int kind, uint32_t groups, uint32_t prims_n, uint32_t per) {
      if (!cmd_timing || recs[cur].size() + 1 >= kCmdQ) return;
      recs[cur].push_back({kind, groups, prims_n, per});
      vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, cmd_timing, qbase + uint32_t(recs[cur].size()));
    };
    for (const Cmd& c : cmds) {
      switch (c.kind) {
        case Cmd::kDraw:
          if (timing) {
            ++timed_runs;
            timed_prims += c.draw.count;
            timed_groups += uint64_t(c.groups_x) * c.groups_y;
          }
          use(c.pipe ? c.pipe : draw_pipe);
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
          // Only the blocks the textures can read: their memory, then their
          // shadow (128 slots a block, and sx * sy sub-samples a slot).
          if (!c.hi) continue;
          use(snapshot_pipe);
          const uint32_t sp[3] = {c.lo, c.hi, sx * sy};
          vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof sp, sp);
          vkCmdDispatch(cmd, c.hi, 1, 1);
          compute_barrier();
          stamp(4, c.hi, 0, 0);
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
      stamp(int(c.kind), c.groups_x * std::max(1u, c.groups_y), c.kind == Cmd::kDraw ? c.draw.count : 0,
            c.kind == Cmd::kDraw ? c.draw.per : 0);
    }
    if (req.on) {
      use(display_pipe);
      vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof req.params, &req.params);
      vkCmdDispatch(cmd, (req.params.out_w + 15) / 16, (req.params.out_h + 15) / 16, 1);
      stamp(6, 0, 0, 0);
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

double VulkanBackend::gpu_ms() const { return impl_->timing ? impl_->gpu_ns_total / 1e6 : -1.0; }
double VulkanBackend::wait_ms() const { return impl_->fence_wait_ns / 1e6; }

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

int VulkanBackend::scale() const { return int(impl_->out_scale); }

void VulkanBackend::samples(const Options& o, uint32_t& x, uint32_t& y) {
  const uint32_t scale = std::clamp(o.scale, 1u, 4u);
  y = scale * std::clamp(o.aa, 1u, 2u);
  // Two sub-samples per screen pixel at most (448 rows a frame), never
  // fewer than the scale asks for.
  if (o.output_height) y = std::min(y, std::max(scale, 2 * o.output_height / 448));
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
