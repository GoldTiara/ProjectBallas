// SPDX-License-Identifier: GPL-3.0-or-later
#include "hlr/vulkan/hlr_vulkan.h"
#include "hlr/vulkan/range_allocator.h"

#include <vulkan/vulkan.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>

#include "game/sa_engine.h"

namespace ballas::hlr {

namespace {

const uint32_t kVertSpv[] =
#include "hlr.vert.spv.inc"
    ;
const uint32_t kSkinVertSpv[] =
#include "hlr_skin.vert.spv.inc"
    ;
const uint32_t kFragSpv[] =
#include "hlr.frag.spv.inc"
    ;

constexpr VkFormat kColourFormat = VK_FORMAT_R8G8B8A8_UNORM;
constexpr VkFormat kDepthFormat = VK_FORMAT_D32_SFLOAT;
constexpr VkFormat kGsDepthFormat = VK_FORMAT_R32_UINT;
constexpr uint64_t kKeepFrames = 300;  // GPU copies unused this long are freed

// The GPU vertex: position, texture coordinates, day and night prelight,
// normal.
struct GpuVertex {
  float pos[3];
  float uv[2];
  uint8_t colour[4];
  uint8_t night[4];
  int8_t normal[4];  // snorm
};
static_assert(sizeof(GpuVertex) == 32);

// The second vertex stream of a skinned geometry: four weights and the
// bones they belong to.
struct GpuSkin {
  uint16_t weights[4];  // unorm
  uint8_t bones[4];
};
static_assert(sizeof(GpuSkin) == 12);

struct PushConstants {
  float mvp[16];  // column-major
  float material[4];
  float flags[4];
  // GS depth = depth[0] / view distance + depth[1]; [2]: environment map
  // coefficient; [3]: the material's ambient coefficient.
  float depth[4];
  // [0]: 1 if the draw is fogged; [1]: 1 for the building pipeline's
  // prelight formula; [2]: 1 if the mesh has night colours; [3]: the
  // developer view (VulkanRenderer::DebugView).
  float fog[4];
};
static_assert(sizeof(PushConstants) == 128);  // Vulkan's guaranteed minimum

// The per-frame storage buffer's first blocks (vec4 indices): the frame's
// globals, then the data of unlit items.
constexpr uint32_t kGlobalsBlock = 0;
constexpr uint32_t kUnlitBlock = 3;
static_assert(kUnlitBlock == kGlobalsBlock + 3, "the globals are three vec4s");

// A range of one of the heap's blocks (block < 0: none).
struct Placement {
  int block = -1;
  VkDeviceSize offset = 0;
};

struct Buffer {
  VkBuffer buffer = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;  // its own allocation, or null when placed in the heap
  Placement placed;
  void* mapped = nullptr;
};

// Device memory in large blocks, handed out in ranges (RangeAllocator):
// allocating memory for every model, texture and staging buffer cost up to
// tens of milliseconds a frame when the game streamed a new area in.
// Buffers and images get blocks of their own, so the device's
// bufferImageGranularity never matters; requests over a quarter of a block
// get their own allocation.
class MemoryHeap {
 public:
  static constexpr VkDeviceSize kBlockSize = VkDeviceSize(64) << 20;

  void init(VkDevice device) { device_ = device; }

  // Places `req` in a block of memory type `type`; `mapped` gets the host
  // address when the type is host visible (`host`). False: allocate it
  // separately.
  bool place(const VkMemoryRequirements& req, uint32_t type, bool image, bool host, Placement& out,
             VkDeviceMemory& memory, VkDeviceSize& offset, void** mapped) {
    if (req.size > kBlockSize / 4) return false;
    for (int pass = 0; pass < 2; ++pass) {
      for (size_t i = 0; i < blocks_.size(); ++i) {
        Block& b = blocks_[i];
        if (b.type != type || b.image != image || !b.memory) continue;
        VkDeviceSize at = 0;
        if (!b.ranges.allocate(req.size, req.alignment, at)) continue;
        out.block = int(i);
        out.offset = at;
        memory = b.memory;
        offset = at;
        if (mapped) *mapped = b.mapped ? static_cast<uint8_t*>(b.mapped) + at : nullptr;
        return true;
      }
      if (pass == 0 && !grow(type, image, host)) return false;
    }
    return false;
  }

  void release(Placement& p) {
    if (p.block >= 0 && size_t(p.block) < blocks_.size()) blocks_[size_t(p.block)].ranges.release(p.offset);
    p = Placement();
  }

  void destroy() {
    for (Block& b : blocks_)
      if (b.memory) vkFreeMemory(device_, b.memory, nullptr);
    blocks_.clear();
  }

 private:
  struct Block {
    VkDeviceMemory memory = VK_NULL_HANDLE;
    uint32_t type = 0;
    bool image = false;
    void* mapped = nullptr;
    RangeAllocator ranges;
  };
  bool grow(uint32_t type, bool image, bool host) {
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = kBlockSize;
    mai.memoryTypeIndex = type;
    Block b;
    if (vkAllocateMemory(device_, &mai, nullptr, &b.memory) != VK_SUCCESS) return false;
    if (host && vkMapMemory(device_, b.memory, 0, VK_WHOLE_SIZE, 0, &b.mapped) != VK_SUCCESS) {
      vkFreeMemory(device_, b.memory, nullptr);
      return false;
    }
    b.type = type;
    b.image = image;
    b.ranges = RangeAllocator(kBlockSize);
    blocks_.push_back(std::move(b));
    return true;
  }

  VkDevice device_ = VK_NULL_HANDLE;
  std::vector<Block> blocks_;
};

struct GpuMesh {
  uint32_t first_index = 0, index_count = 0;
  int32_t vertex_offset = 0;
  uint32_t raster = 0, colour = 0;
  bool vertex_colours = false;
  bool night_colours = false;  // a day/night prelight pair
  uint8_t min_alpha = 0xFF;    // the lowest vertex colour alpha, day or night
};

struct GpuGeometry {
  Buffer vertices, indices;
  VkDeviceSize skin_offset = 0;  // where the GpuSkin stream starts in `vertices`, if skinned
  bool skinned = false;
  std::vector<GpuMesh> meshes;
  uint64_t last_used = 0;
};

struct GpuTexture {
  VkImage image = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;  // its own allocation, or null when placed in the heap
  Placement placed;
  VkImageView view = VK_NULL_HANDLE;
  VkDescriptorSet set = VK_NULL_HANDLE;
  bool alpha = false;  // has texels that are not opaque
  uint64_t last_used = 0;
};

// 4x4 column-major matrices.
struct Mat4 {
  float m[16] = {};
  float& at(int row, int col) { return m[col * 4 + row]; }
  float at(int row, int col) const { return m[col * 4 + row]; }
};

Mat4 mul(const Mat4& a, const Mat4& b) {
  Mat4 r;
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 4; ++j) {
      float s = 0;
      for (int k = 0; k < 4; ++k) s += a.at(i, k) * b.at(k, j);
      r.at(i, j) = s;
    }
  return r;
}

// RenderWare's world matrix (rows right, up, at, position) as a Mat4.
Mat4 world_matrix(const float w[4][3]) {
  Mat4 r;
  for (int c = 0; c < 4; ++c)
    for (int k = 0; k < 3; ++k) r.at(k, c) = w[c][k];
  r.at(3, 3) = 1;
  return r;
}

// World to clip space for the game's camera, with Vulkan's conventions
// (y down, depth 0 to 1).
Mat4 view_projection(const CameraInfo& cam) {
  const float* up = cam.up;
  const float* at = cam.at;
  const float right[3] = {at[1] * up[2] - at[2] * up[1], at[2] * up[0] - at[0] * up[2], at[0] * up[1] - at[1] * up[0]};
  Mat4 view;
  const float* rows[3] = {right, up, at};
  for (int r = 0; r < 3; ++r) {
    float t = 0;
    for (int k = 0; k < 3; ++k) {
      view.at(r, k) = rows[r][k];
      t += rows[r][k] * cam.pos[k];
    }
    view.at(r, 3) = -t;
  }
  view.at(3, 3) = 1;
  const float n = std::max(cam.near_plane, 0.01f), f = std::max(cam.far_plane, n * 2);
  Mat4 proj;
  proj.at(0, 0) = 1.0f / std::max(cam.view_window[0], 1e-3f);
  proj.at(1, 1) = -1.0f / std::max(cam.view_window[1], 1e-3f);
  proj.at(2, 2) = f / (f - n);
  proj.at(2, 3) = -f * n / (f - n);
  proj.at(3, 2) = 1;
  return mul(proj, view);
}

// Gives transparent texels the colour of their opaque neighbours, so that
// filtering and mipmaps do not pull the (usually black) colour of cut-out
// areas into the edges of foliage and fences. Pull-push: the opaque texels
// are averaged down a pyramid of halved levels, then every transparent
// texel takes the colour of the nearest level above that has one. Linear
// in the texel count; the earlier dilation, eight passes over the whole
// texture, took tens of milliseconds for the PC release's large textures.
void bleed_transparent(std::vector<uint32_t>& px, uint32_t w, uint32_t h) {
  struct Texel {
    float r = 0, g = 0, b = 0, n = 0;  // colour sums of n opaque texels
  };
  struct Level {
    uint32_t w, h;
    std::vector<Texel> t;
  };
  std::vector<Level> levels;
  levels.push_back({w, h, std::vector<Texel>(px.size())});
  bool any = false, all = true;
  for (size_t i = 0; i < px.size(); ++i)
    if ((px[i] >> 24) >= 0x80) {
      levels[0].t[i] = {float(px[i] & 0xFF), float((px[i] >> 8) & 0xFF), float((px[i] >> 16) & 0xFF), 1.0f};
      any = true;
    } else {
      all = false;
    }
  if (!any || all) return;
  while (levels.back().w > 1 || levels.back().h > 1) {
    const Level& a = levels.back();
    Level b{std::max(1u, (a.w + 1) / 2), std::max(1u, (a.h + 1) / 2), {}};
    b.t.resize(size_t(b.w) * b.h);
    for (uint32_t y = 0; y < a.h; ++y)
      for (uint32_t x = 0; x < a.w; ++x) {
        const Texel& s = a.t[size_t(y) * a.w + x];
        Texel& d = b.t[size_t(y / 2) * b.w + x / 2];
        d.r += s.r, d.g += s.g, d.b += s.b, d.n += s.n;
      }
    levels.push_back(std::move(b));
  }
  // Push: a level's empty texels take their parent's average.
  for (size_t l = levels.size() - 1; l-- > 0;) {
    Level& a = levels[l];
    const Level& up = levels[l + 1];
    for (uint32_t y = 0; y < a.h; ++y)
      for (uint32_t x = 0; x < a.w; ++x) {
        Texel& t = a.t[size_t(y) * a.w + x];
        if (t.n > 0) continue;
        const Texel& p = up.t[size_t(y / 2) * up.w + x / 2];
        t = {p.r / p.n, p.g / p.n, p.b / p.n, 1.0f};
      }
  }
  for (size_t i = 0; i < px.size(); ++i) {
    if ((px[i] >> 24) >= 0x80) continue;
    const Texel& t = levels[0].t[i];
    const uint32_t r = uint32_t(t.r / t.n + 0.5f), g = uint32_t(t.g / t.n + 0.5f), b = uint32_t(t.b / t.n + 0.5f);
    px[i] = (px[i] & 0xFF000000u) | std::min(r, 255u) | (std::min(g, 255u) << 8) | (std::min(b, 255u) << 16);
  }
}

}  // namespace

struct VulkanRenderer::Impl {
  VulkanRenderer::Options opts;
  std::shared_ptr<gpu::VulkanDevice> dev;  // may be shared with the GS backend
  VkInstance instance = VK_NULL_HANDLE;
  VkPhysicalDevice gpu = VK_NULL_HANDLE;
  VkPhysicalDeviceMemoryProperties mem_props{};
  MemoryHeap heap;
  VkDevice device = VK_NULL_HANDLE;
  uint32_t queue_family = 0;
  VkQueue queue = VK_NULL_HANDLE;
  VkCommandPool pool = VK_NULL_HANDLE;
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  VkFence fence = VK_NULL_HANDLE;
  VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
  float anisotropy = 1.0f;

  // Targets.
  VkImage colour = VK_NULL_HANDLE, depth = VK_NULL_HANDLE, resolve = VK_NULL_HANDLE;
  VkDeviceMemory colour_mem = VK_NULL_HANDLE, depth_mem = VK_NULL_HANDLE, resolve_mem = VK_NULL_HANDLE;
  VkImageView colour_view = VK_NULL_HANDLE, depth_view = VK_NULL_HANDLE, resolve_view = VK_NULL_HANDLE;
  // With Options::gs_depth: the GS depth of every pixel, and its readback.
  VkImage gs_depth = VK_NULL_HANDLE;
  VkDeviceMemory gs_depth_mem = VK_NULL_HANDLE;
  VkImageView gs_depth_view = VK_NULL_HANDLE;
  Buffer gs_depth_readback;
  Buffer layer;  // colour plane then GS depth plane, for the GS backend (render_layer)
  VkRenderPass render_pass = VK_NULL_HANDLE;
  VkFramebuffer framebuffer = VK_NULL_HANDLE;
  Buffer readback;

  VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
  VkPipelineLayout layout = VK_NULL_HANDLE;
  VkPipeline pipeline = VK_NULL_HANDLE;
  VkPipeline skin_pipeline = VK_NULL_HANDLE;
  // Translucent materials (material alpha below 255): blended, no depth
  // writes. They need independentBlend when the GS depth target is on, since
  // an integer target cannot blend; without it they are drawn opaque.
  VkPipeline blend_pipeline = VK_NULL_HANDLE, blend_skin_pipeline = VK_NULL_HANDLE;
  // Blended with depth writes (cut-out meshes); null without blending.
  VkPipeline cutout_pipeline = VK_NULL_HANDLE, cutout_skin_pipeline = VK_NULL_HANDLE;
  // Wireframe (developer menu): lines, opaque, with depth writes; null
  // without the fillModeNonSolid feature.
  VkPipeline wire_pipeline = VK_NULL_HANDLE, wire_skin_pipeline = VK_NULL_HANDLE;
  VulkanRenderer::DebugView debug_view = VulkanRenderer::DebugView::kFinal;
  bool wireframe = false;
  // The frame's per-draw data (vec4s): each item's lights, then a skinned
  // item's bone matrices (three columns each).
  VkDescriptorSetLayout item_layout = VK_NULL_HANDLE;
  VkDescriptorSet item_set = VK_NULL_HANDLE;
  Buffer items;
  VkDeviceSize items_capacity = 0;
  VkDescriptorPool desc_pool = VK_NULL_HANDLE;
  VkSampler sampler = VK_NULL_HANDLE;
  // Immediate-mode batches (sky, clouds): pipelines made on first use for
  // each primitive and blend combination, and a vertex buffer rewritten
  // every frame (begin() waits for the frame before).
  VkShaderModule vs_module = VK_NULL_HANDLE, fs_module = VK_NULL_HANDLE;
  VkBool32 gs_depth_on = VK_FALSE;
  std::unordered_map<uint32_t, VkPipeline> imm_pipelines;
  Buffer imm;
  VkDeviceSize imm_capacity = 0;
  GpuTexture white;

  std::unordered_map<uint64_t, GpuGeometry> geometries;  // by GeometryEntry::id
  std::unordered_map<uint64_t, GpuTexture> textures;     // by TextureEntry::id
  std::vector<Buffer> staging;                           // freed once the frame is done
  uint64_t frame = 0;

  ~Impl() {
    if (device) {
      vkDeviceWaitIdle(device);
      for (auto& [id, g] : geometries) free_geometry(g);
      for (auto& [id, t] : textures) free_texture(t);
      free_texture(white);
      for (Buffer& b : staging) free_buffer(b);
      free_buffer(readback);
      free_buffer(gs_depth_readback);
      free_buffer(layer);
      free_buffer(items);
      free_buffer(imm);
      for (auto& [key, p] : imm_pipelines) vkDestroyPipeline(device, p, nullptr);
      vkDestroyShaderModule(device, vs_module, nullptr);
      vkDestroyShaderModule(device, fs_module, nullptr);
      vkDestroySampler(device, sampler, nullptr);
      vkDestroyDescriptorPool(device, desc_pool, nullptr);
      vkDestroyPipeline(device, pipeline, nullptr);
      vkDestroyPipeline(device, skin_pipeline, nullptr);
      vkDestroyPipeline(device, blend_pipeline, nullptr);
      vkDestroyPipeline(device, blend_skin_pipeline, nullptr);
      vkDestroyPipeline(device, cutout_pipeline, nullptr);
      vkDestroyPipeline(device, cutout_skin_pipeline, nullptr);
      vkDestroyPipeline(device, wire_pipeline, nullptr);
      vkDestroyPipeline(device, wire_skin_pipeline, nullptr);
      vkDestroyPipelineLayout(device, layout, nullptr);
      vkDestroyDescriptorSetLayout(device, set_layout, nullptr);
      vkDestroyDescriptorSetLayout(device, item_layout, nullptr);
      vkDestroyFramebuffer(device, framebuffer, nullptr);
      vkDestroyRenderPass(device, render_pass, nullptr);
      for (VkImageView v : {colour_view, depth_view, resolve_view, gs_depth_view}) vkDestroyImageView(device, v, nullptr);
      for (VkImage i : {colour, depth, resolve, gs_depth}) vkDestroyImage(device, i, nullptr);
      for (VkDeviceMemory m : {colour_mem, depth_mem, resolve_mem, gs_depth_mem}) vkFreeMemory(device, m, nullptr);
      vkDestroyFence(device, fence, nullptr);
      vkDestroyCommandPool(device, pool, nullptr);
      heap.destroy();
    }
  }

  uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags want) const {
    for (uint32_t i = 0; i < mem_props.memoryTypeCount; ++i)
      if ((bits & (1u << i)) && (mem_props.memoryTypes[i].propertyFlags & want) == want) return i;
    return ~0u;
  }

  bool make_buffer(VkDeviceSize size, VkBufferUsageFlags usage, bool host, Buffer& out) {
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = std::max<VkDeviceSize>(size, 16);
    bci.usage = usage;
    if (vkCreateBuffer(device, &bci, nullptr, &out.buffer) != VK_SUCCESS) return false;
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(device, out.buffer, &req);
    const VkMemoryPropertyFlags want = host ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
                                            : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = memory_type(req.memoryTypeBits, want);
    if (mai.memoryTypeIndex == ~0u) mai.memoryTypeIndex = memory_type(req.memoryTypeBits, 0);
    const bool mappable =
        host && (mem_props.memoryTypes[mai.memoryTypeIndex].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkDeviceSize offset = 0;
    if (heap.place(req, mai.memoryTypeIndex, false, mappable, out.placed, mem, offset, &out.mapped)) {
      vkBindBufferMemory(device, out.buffer, mem, offset);
      return true;
    }
    if (vkAllocateMemory(device, &mai, nullptr, &out.memory) != VK_SUCCESS) return false;
    vkBindBufferMemory(device, out.buffer, out.memory, 0);
    if (host) vkMapMemory(device, out.memory, 0, VK_WHOLE_SIZE, 0, &out.mapped);
    return true;
  }

  void free_buffer(Buffer& b) {
    if (b.buffer) vkDestroyBuffer(device, b.buffer, nullptr);
    if (b.memory) vkFreeMemory(device, b.memory, nullptr);
    heap.release(b.placed);
    b = Buffer();
  }

  bool make_image(uint32_t w, uint32_t h, uint32_t mips, VkFormat format, VkSampleCountFlagBits s,
                  VkImageUsageFlags usage, VkImageAspectFlags aspect, VkImage& image, VkDeviceMemory& mem,
                  VkImageView& view, Placement* placed = nullptr) {
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = format;
    ici.extent = {w, h, 1};
    ici.mipLevels = mips;
    ici.arrayLayers = 1;
    ici.samples = s;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = usage;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(device, &ici, nullptr, &image) != VK_SUCCESS) return false;
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(device, image, &req);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkDeviceMemory block = VK_NULL_HANDLE;
    VkDeviceSize offset = 0;
    if (placed && heap.place(req, mai.memoryTypeIndex, true, false, *placed, block, offset, nullptr)) {
      vkBindImageMemory(device, image, block, offset);
    } else {
      if (vkAllocateMemory(device, &mai, nullptr, &mem) != VK_SUCCESS) return false;
      vkBindImageMemory(device, image, mem, 0);
    }
    VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = image;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = format;
    vci.subresourceRange = {aspect, 0, mips, 0, 1};
    return vkCreateImageView(device, &vci, nullptr, &view) == VK_SUCCESS;
  }

  void free_texture(GpuTexture& t) {
    if (t.set) vkFreeDescriptorSets(device, desc_pool, 1, &t.set);
    if (t.view) vkDestroyImageView(device, t.view, nullptr);
    if (t.image) vkDestroyImage(device, t.image, nullptr);
    if (t.memory) vkFreeMemory(device, t.memory, nullptr);
    heap.release(t.placed);
    t = GpuTexture();
  }

  void free_geometry(GpuGeometry& g) {
    free_buffer(g.vertices);
    free_buffer(g.indices);
  }

  void barrier(VkImage image, uint32_t base_mip, uint32_t mips, VkImageLayout from, VkImageLayout to,
               VkAccessFlags src, VkAccessFlags dst, VkPipelineStageFlags src_stage, VkPipelineStageFlags dst_stage) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = src;
    b.dstAccessMask = dst;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, base_mip, mips, 0, 1};
    vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, nullptr, 0, nullptr, 1, &b);
  }

  // Records the upload of an RGBA8 image with a full mip chain into `cmd`.
  bool upload_texture(const Image& img, GpuTexture& t) {
    const uint32_t w = std::max(1u, img.width), h = std::max(1u, img.height);
    uint32_t mips = 1;
    while ((std::max(w, h) >> mips) > 0) ++mips;
    if (!make_image(w, h, mips, kColourFormat, VK_SAMPLE_COUNT_1_BIT,
                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                    VK_IMAGE_ASPECT_COLOR_BIT, t.image, t.memory, t.view, &t.placed))
      return false;
    Buffer stage;
    const VkDeviceSize bytes = VkDeviceSize(w) * h * 4;
    if (!make_buffer(bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true, stage)) return false;
    for (uint32_t v : img.rgba)
      if ((v >> 24) != 0xFF) { t.alpha = true; break; }
    if (img.rgba.size() == size_t(w) * h) {
      if (t.alpha) {
        std::vector<uint32_t> px = img.rgba;
        bleed_transparent(px, w, h);
        std::memcpy(stage.mapped, px.data(), bytes);
      } else {
        std::memcpy(stage.mapped, img.rgba.data(), bytes);
      }
    } else {
      std::memset(stage.mapped, 0xFF, bytes);
    }
    staging.push_back(stage);

    barrier(t.image, 0, mips, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {w, h, 1};
    vkCmdCopyBufferToImage(cmd, stage.buffer, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    // Each level from the one above it.
    int32_t mw = int32_t(w), mh = int32_t(h);
    for (uint32_t i = 1; i < mips; ++i) {
      barrier(t.image, i - 1, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
              VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
              VK_PIPELINE_STAGE_TRANSFER_BIT);
      VkImageBlit blit{};
      blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, i - 1, 0, 1};
      blit.srcOffsets[1] = {mw, mh, 1};
      mw = std::max(1, mw / 2);
      mh = std::max(1, mh / 2);
      blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, i, 0, 1};
      blit.dstOffsets[1] = {mw, mh, 1};
      vkCmdBlitImage(cmd, t.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     1, &blit, VK_FILTER_LINEAR);
    }
    if (mips > 1)
      barrier(t.image, 0, mips - 1, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
              VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
              VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    barrier(t.image, mips - 1, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);

    VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dai.descriptorPool = desc_pool;
    dai.descriptorSetCount = 1;
    dai.pSetLayouts = &set_layout;
    if (vkAllocateDescriptorSets(device, &dai, &t.set) != VK_SUCCESS) return false;
    VkDescriptorImageInfo dii{sampler, t.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet wds{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    wds.dstSet = t.set;
    wds.descriptorCount = 1;
    wds.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    wds.pImageInfo = &dii;
    vkUpdateDescriptorSets(device, 1, &wds, 0, nullptr);
    return true;
  }

  // Records the upload of a decoded geometry into device-local buffers.
  bool upload_geometry(const GeometryEntry& e, GpuGeometry& out) {
    std::vector<GpuVertex> verts;
    std::vector<GpuSkin> skin;
    std::vector<uint32_t> indices;
    bool skinned = false;
    for (const auto& gm : e.meshes) skinned |= (gm.mesh.attrs & kAttrWeights) != 0;
    for (size_t k = 0; k < e.meshes.size(); ++k) {
      const Mesh& m = e.meshes[k].mesh;
      GpuMesh gm;
      gm.first_index = uint32_t(indices.size());
      gm.index_count = uint32_t(m.indices.size());
      gm.vertex_offset = int32_t(verts.size());
      gm.raster = e.rasters[k];
      gm.colour = e.colours[k];
      gm.vertex_colours = (m.attrs & kAttrColour) != 0;
      gm.night_colours = gm.vertex_colours && (m.attrs & kAttrNightColour) != 0;
      if (gm.vertex_colours)
        for (const Vertex& v : m.vertices)
          gm.min_alpha = std::min({gm.min_alpha, v.colour[3], gm.night_colours ? v.night[3] : uint8_t(0xFF)});
      out.meshes.push_back(gm);
      for (const Vertex& v : m.vertices) {
        GpuVertex g;
        std::memcpy(g.pos, v.pos, sizeof g.pos);
        std::memcpy(g.uv, v.uv, sizeof g.uv);
        std::memcpy(g.colour, v.colour, 4);
        std::memcpy(g.night, v.night, 4);
        for (int i = 0; i < 3; ++i) g.normal[i] = int8_t(std::lround(std::clamp(v.normal[i], -1.0f, 1.0f) * 127.0f));
        g.normal[3] = 0;
        verts.push_back(g);
        if (skinned) {
          GpuSkin sk;
          for (int i = 0; i < 4; ++i) {
            sk.weights[i] = uint16_t(std::lround(std::clamp(v.weights[i], 0.0f, 1.0f) * 65535.0f));
            sk.bones[i] = v.bones[i];
          }
          skin.push_back(sk);
        }
      }
      indices.insert(indices.end(), m.indices.begin(), m.indices.end());
    }
    if (verts.empty() || indices.empty()) return false;
    // Vertices, then the skin stream (4-byte aligned), in one buffer.
    const VkDeviceSize vv = verts.size() * sizeof(GpuVertex), vs = skin.size() * sizeof(GpuSkin);
    const VkDeviceSize vb = vv + vs, ib = indices.size() * 4;
    out.skinned = skinned;
    out.skin_offset = vv;
    Buffer stage;
    if (!make_buffer(vb + ib, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true, stage)) return false;
    std::memcpy(stage.mapped, verts.data(), vv);
    if (vs) std::memcpy(static_cast<uint8_t*>(stage.mapped) + vv, skin.data(), vs);
    std::memcpy(static_cast<uint8_t*>(stage.mapped) + vb, indices.data(), ib);
    staging.push_back(stage);
    if (!make_buffer(vb, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, false, out.vertices) ||
        !make_buffer(ib, VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, false, out.indices))
      return false;
    VkBufferCopy c1{0, 0, vb}, c2{vb, 0, ib};
    vkCmdCopyBuffer(cmd, stage.buffer, out.vertices.buffer, 1, &c1);
    vkCmdCopyBuffer(cmd, stage.buffer, out.indices.buffer, 1, &c2);
    return true;
  }

  bool init(const VulkanRenderer::Options& o, std::string* error) {
    opts = o;
    auto fail = [error](const char* what) {
      if (error) *error = what;
      return false;
    };
    dev = o.device ? o.device : gpu::VulkanDevice::create(error);
    if (!dev) return false;
    instance = dev->instance();
    gpu = dev->gpu();
    device = dev->device();
    heap.init(device);
    queue = dev->queue();
    queue_family = dev->queue_family();
    mem_props = dev->memory_properties();
    const VkPhysicalDeviceProperties& props = dev->properties();
    const VkSampleCountFlags counts =
        props.limits.framebufferColorSampleCounts & props.limits.framebufferDepthSampleCounts;
    // GS depth values cannot be resolved: that mode draws one sample a pixel.
    for (uint32_t s = o.gs_depth ? 1u : std::min(o.msaa, 64u); s > 1; s >>= 1)
      if (counts & s) {
        samples = VkSampleCountFlagBits(s);
        break;
      }
    if (dev->anisotropy() && o.anisotropy > 1)
      anisotropy = std::min(o.anisotropy, props.limits.maxSamplerAnisotropy);
    std::fprintf(stderr, "[hlr] Vulkan renderer on %s, %ux%u, %ux MSAA, %gx anisotropic filtering\n",
                 props.deviceName, o.width, o.height, unsigned(samples), anisotropy);

    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = queue_family;
    if (vkCreateCommandPool(device, &cpci, nullptr, &pool) != VK_SUCCESS) return fail("vkCreateCommandPool failed");
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    vkAllocateCommandBuffers(device, &cbai, &cmd);
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    vkCreateFence(device, &fci, nullptr, &fence);

    // Targets: multisampled colour and depth, resolved into a plain image.
    const bool ms = samples != VK_SAMPLE_COUNT_1_BIT;
    if (ms && !make_image(o.width, o.height, 1, kColourFormat, samples,
                          VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT,
                          VK_IMAGE_ASPECT_COLOR_BIT, colour, colour_mem, colour_view))
      return fail("cannot create the colour target");
    if (!make_image(o.width, o.height, 1, kDepthFormat, samples, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                    VK_IMAGE_ASPECT_DEPTH_BIT, depth, depth_mem, depth_view))
      return fail("cannot create the depth target");
    if (!make_image(o.width, o.height, 1, kColourFormat, VK_SAMPLE_COUNT_1_BIT,
                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT,
                    resolve, resolve_mem, resolve_view))
      return fail("cannot create the output image");
    if (!make_buffer(VkDeviceSize(o.width) * o.height * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, readback))
      return fail("cannot create the readback buffer");
    if (o.gs_depth &&
        (!make_image(o.width, o.height, 1, kGsDepthFormat, VK_SAMPLE_COUNT_1_BIT,
                     VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT,
                     gs_depth, gs_depth_mem, gs_depth_view) ||
         !make_buffer(VkDeviceSize(o.width) * o.height * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true,
                      gs_depth_readback)))
      return fail("cannot create the GS depth target");
    if (o.gs_depth && !make_buffer(2 * VkDeviceSize(o.width) * o.height * 4,
                                   VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false, layer))
      return fail("cannot create the layer buffer");

    VkAttachmentDescription att[4] = {};
    att[0].format = kColourFormat;  // drawn into (the output itself without MSAA)
    att[0].samples = samples;
    att[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    att[0].storeOp = ms ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE;
    att[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att[0].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    att[0].finalLayout = ms ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    att[1].format = kDepthFormat;
    att[1].samples = samples;
    att[1].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    att[1].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att[1].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    att[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    att[2] = att[0];  // the resolve target
    att[2].samples = VK_SAMPLE_COUNT_1_BIT;
    att[2].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att[2].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att[2].finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    // Attachments in order: drawn colour, depth, [resolve], [GS depth].
    const uint32_t gs_index = ms ? 3 : 2;
    uint32_t att_count = gs_index;
    if (o.gs_depth) {
      att[gs_index] = att[0];
      att[gs_index].format = kGsDepthFormat;
      att[gs_index].samples = VK_SAMPLE_COUNT_1_BIT;
      att[gs_index].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
      att[gs_index].finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
      ++att_count;
    }
    VkAttachmentReference crefs[2] = {{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
                                      {gs_index, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}};
    VkAttachmentReference dref{1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkAttachmentReference rref{2, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = o.gs_depth ? 2 : 1;
    sub.pColorAttachments = crefs;
    sub.pDepthStencilAttachment = &dref;
    if (ms) sub.pResolveAttachments = &rref;
    VkSubpassDependency dep{};
    dep.srcSubpass = 0;
    dep.dstSubpass = VK_SUBPASS_EXTERNAL;
    dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dep.dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
    dep.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    VkRenderPassCreateInfo rpci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rpci.attachmentCount = att_count;
    rpci.pAttachments = att;
    rpci.subpassCount = 1;
    rpci.pSubpasses = &sub;
    rpci.dependencyCount = 1;
    rpci.pDependencies = &dep;
    if (vkCreateRenderPass(device, &rpci, nullptr, &render_pass) != VK_SUCCESS) return fail("vkCreateRenderPass failed");
    VkImageView views[4] = {ms ? colour_view : resolve_view, depth_view, resolve_view, gs_depth_view};
    if (!ms) views[2] = gs_depth_view;
    VkFramebufferCreateInfo fbci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fbci.renderPass = render_pass;
    fbci.attachmentCount = att_count;
    fbci.pAttachments = views;
    fbci.width = o.width;
    fbci.height = o.height;
    fbci.layers = 1;
    if (vkCreateFramebuffer(device, &fbci, nullptr, &framebuffer) != VK_SUCCESS) return fail("vkCreateFramebuffer failed");

    // Pipeline.
    VkDescriptorSetLayoutBinding bind{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT,
                                      nullptr};
    VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dslci.bindingCount = 1;
    dslci.pBindings = &bind;
    vkCreateDescriptorSetLayout(device, &dslci, nullptr, &set_layout);
    VkDescriptorSetLayoutBinding item_bind{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr};
    dslci.pBindings = &item_bind;
    vkCreateDescriptorSetLayout(device, &dslci, nullptr, &item_layout);
    const VkDescriptorSetLayout set_layouts[3] = {set_layout, item_layout, set_layout};  // texture, items, environment map
    VkPushConstantRange pcr{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(PushConstants)};
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 3;
    plci.pSetLayouts = set_layouts;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &pcr;
    vkCreatePipelineLayout(device, &plci, nullptr, &layout);

    auto module = [&](const uint32_t* code, size_t size) {
      VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
      smci.codeSize = size;
      smci.pCode = code;
      VkShaderModule m = VK_NULL_HANDLE;
      vkCreateShaderModule(device, &smci, nullptr, &m);
      return m;
    };
    VkShaderModule vs = module(kVertSpv, sizeof kVertSpv), fs = module(kFragSpv, sizeof kFragSpv),
                   skin_vs = module(kSkinVertSpv, sizeof kSkinVertSpv);
    VkPipelineShaderStageCreateInfo stages[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO},
                                                 {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vs;
    stages[0].pName = "main";
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fs;
    stages[1].pName = "main";
    const VkBool32 gs_depth_on_value = o.gs_depth ? VK_TRUE : VK_FALSE;
    VkSpecializationMapEntry sme{0, 0, sizeof(VkBool32)};
    VkSpecializationInfo spec{1, &sme, sizeof gs_depth_on_value, &gs_depth_on_value};
    stages[1].pSpecializationInfo = &spec;
    // Skinned atomics have a second stream: weights and bones.
    VkVertexInputBindingDescription vib[2] = {{0, sizeof(GpuVertex), VK_VERTEX_INPUT_RATE_VERTEX},
                                              {1, sizeof(GpuSkin), VK_VERTEX_INPUT_RATE_VERTEX}};
    VkVertexInputAttributeDescription via[7] = {
        {0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(GpuVertex, pos)},
        {1, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(GpuVertex, uv)},
        {2, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(GpuVertex, colour)},
        {3, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(GpuVertex, night)},
        {6, 0, VK_FORMAT_R8G8B8A8_SNORM, offsetof(GpuVertex, normal)},
        {4, 1, VK_FORMAT_R16G16B16A16_UNORM, offsetof(GpuSkin, weights)},
        {5, 1, VK_FORMAT_R8G8B8A8_UINT, offsetof(GpuSkin, bones)},
    };
    VkPipelineVertexInputStateCreateInfo vis{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vis.vertexBindingDescriptionCount = 1;
    vis.pVertexBindingDescriptions = vib;
    vis.vertexAttributeDescriptionCount = 5;
    vis.pVertexAttributeDescriptions = via;
    VkPipelineInputAssemblyStateCreateInfo ias{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ias.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vps{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vps.viewportCount = 1;
    vps.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;  // the PS2 draws both sides unless the microprogram culls
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo mss{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    mss.rasterizationSamples = samples;
    mss.alphaToCoverageEnable = VK_FALSE;
    VkPipelineDepthStencilStateCreateInfo dss{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    dss.depthTestEnable = VK_TRUE;
    dss.depthWriteEnable = VK_TRUE;
    dss.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
    VkPipelineColorBlendAttachmentState cba[2] = {};
    // RGB only: alpha stays at the clear value (opaque), whatever the
    // texture's alpha was.
    cba[0].colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;
    cba[1] = cba[0];  // identical without independentBlend (the GS depth target has R only)
    VkPipelineColorBlendStateCreateInfo cbs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cbs.attachmentCount = o.gs_depth ? 2 : 1;
    cbs.pAttachments = cba;
    VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    ds.dynamicStateCount = 2;
    ds.pDynamicStates = dyn;
    VkGraphicsPipelineCreateInfo gpci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gpci.stageCount = 2;
    gpci.pStages = stages;
    gpci.pVertexInputState = &vis;
    gpci.pInputAssemblyState = &ias;
    gpci.pViewportState = &vps;
    gpci.pRasterizationState = &rs;
    gpci.pMultisampleState = &mss;
    gpci.pDepthStencilState = &dss;
    gpci.pColorBlendState = &cbs;
    gpci.pDynamicState = &ds;
    gpci.layout = layout;
    gpci.renderPass = render_pass;
    VkResult pr = vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gpci, nullptr, &pipeline);
    if (pr == VK_SUCCESS) {
      stages[0].module = skin_vs;
      vis.vertexBindingDescriptionCount = 2;
      vis.vertexAttributeDescriptionCount = 7;
      pr = vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gpci, nullptr, &skin_pipeline);
    }
    if (pr == VK_SUCCESS && (!o.gs_depth || dev->independent_blend())) {
      cba[0].blendEnable = VK_TRUE;
      cba[0].srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
      cba[0].dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
      cba[0].colorBlendOp = VK_BLEND_OP_ADD;
      cba[0].srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
      cba[0].dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
      cba[0].alphaBlendOp = VK_BLEND_OP_ADD;
      // Cut out: blended, but writing depth and GS depth (unblended).
      pr = vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gpci, nullptr, &cutout_skin_pipeline);
      if (pr == VK_SUCCESS) {
        stages[0].module = vs;
        vis.vertexBindingDescriptionCount = 1;
        vis.vertexAttributeDescriptionCount = 5;
        pr = vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gpci, nullptr, &cutout_pipeline);
        stages[0].module = skin_vs;
        vis.vertexBindingDescriptionCount = 2;
        vis.vertexAttributeDescriptionCount = 7;
      }
      cba[1] = VkPipelineColorBlendAttachmentState{};  // the GS depth keeps what is behind
      dss.depthWriteEnable = VK_FALSE;
      if (pr == VK_SUCCESS) pr = vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gpci, nullptr, &blend_skin_pipeline);
      if (pr == VK_SUCCESS) {
        stages[0].module = vs;
        vis.vertexBindingDescriptionCount = 1;
        vis.vertexAttributeDescriptionCount = 5;
        pr = vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gpci, nullptr, &blend_pipeline);
      }
    }
    if (pr == VK_SUCCESS && dev->fill_mode_non_solid()) {
      // Wireframe, for the developer menu: optional, so a failure leaves
      // the renderer without it.
      rs.polygonMode = VK_POLYGON_MODE_LINE;
      cba[0] = VkPipelineColorBlendAttachmentState{};
      cba[0].colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;
      cba[1] = cba[0];
      dss.depthWriteEnable = VK_TRUE;
      stages[0].module = vs;
      vis.vertexBindingDescriptionCount = 1;
      vis.vertexAttributeDescriptionCount = 5;
      if (vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gpci, nullptr, &wire_pipeline) == VK_SUCCESS) {
        stages[0].module = skin_vs;
        vis.vertexBindingDescriptionCount = 2;
        vis.vertexAttributeDescriptionCount = 7;
        if (vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gpci, nullptr, &wire_skin_pipeline) != VK_SUCCESS) {
          vkDestroyPipeline(device, wire_pipeline, nullptr);
          wire_pipeline = VK_NULL_HANDLE;
        }
      } else {
        wire_pipeline = VK_NULL_HANDLE;
      }
      rs.polygonMode = VK_POLYGON_MODE_FILL;
    }
    vkDestroyShaderModule(device, skin_vs, nullptr);
    vs_module = vs;
    fs_module = fs;
    gs_depth_on = gs_depth_on_value;
    if (pr != VK_SUCCESS) return fail("vkCreateGraphicsPipelines failed");

    VkDescriptorPoolSize dps[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 8192},
                                   {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}};
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    dpci.maxSets = 8193;
    dpci.poolSizeCount = 2;
    dpci.pPoolSizes = dps;
    vkCreateDescriptorPool(device, &dpci, nullptr, &desc_pool);
    VkDescriptorSetAllocateInfo bdai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    bdai.descriptorPool = desc_pool;
    bdai.descriptorSetCount = 1;
    bdai.pSetLayouts = &item_layout;
    if (vkAllocateDescriptorSets(device, &bdai, &item_set) != VK_SUCCESS || !reserve_items(1024))
      return fail("cannot create the per-draw buffer");

    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    sci.anisotropyEnable = anisotropy > 1 ? VK_TRUE : VK_FALSE;
    sci.maxAnisotropy = anisotropy;
    sci.maxLod = 16.0f;
    vkCreateSampler(device, &sci, nullptr, &sampler);

    // A white texture for untextured meshes.
    begin();
    Image w;
    w.width = w.height = 1;
    w.rgba = {0xFFFFFFFFu};
    if (!upload_texture(w, white)) return fail("cannot create the default texture");
    return submit_and_wait();
  }

  // Makes the per-draw buffer hold at least `count` vec4s. Only between
  // frames: the last frame must be done with it (finish_last).
  bool reserve_items(size_t count) {
    const VkDeviceSize need = VkDeviceSize(count) * 16;
    if (need <= items_capacity) return true;
    VkDeviceSize cap = std::max<VkDeviceSize>(items_capacity, 16 * 1024);
    while (cap < need) cap *= 2;
    free_buffer(items);
    items_capacity = 0;
    if (!make_buffer(cap, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true, items)) return false;
    items_capacity = cap;
    VkDescriptorBufferInfo dbi{items.buffer, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet wds{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    wds.dstSet = item_set;
    wds.descriptorCount = 1;
    wds.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    wds.pBufferInfo = &dbi;
    vkUpdateDescriptorSets(device, 1, &wds, 0, nullptr);
    return true;
  }

  // The last frame submitted without waiting (render_layer) is done:
  // its command buffer and staging buffers can be reused.
  bool in_flight = false;
  void finish_last() {
    if (!in_flight) return;
    vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX);
    in_flight = false;
    for (Buffer& b : staging) free_buffer(b);
    staging.clear();
  }

  // RenderWare's blend functions (RwBlendFunction) as Vulkan factors.
  static VkBlendFactor blend_factor(uint8_t f) {
    switch (f) {
      case RenderStates::kBlendZero: return VK_BLEND_FACTOR_ZERO;
      case RenderStates::kBlendOne: return VK_BLEND_FACTOR_ONE;
      case RenderStates::kBlendSrcColour: return VK_BLEND_FACTOR_SRC_COLOR;
      case RenderStates::kBlendInvSrcColour: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
      case RenderStates::kBlendSrcAlpha: return VK_BLEND_FACTOR_SRC_ALPHA;
      case RenderStates::kBlendInvSrcAlpha: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
      case RenderStates::kBlendDestAlpha: return VK_BLEND_FACTOR_DST_ALPHA;
      case RenderStates::kBlendInvDestAlpha: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
      case RenderStates::kBlendDestColour: return VK_BLEND_FACTOR_DST_COLOR;
      case RenderStates::kBlendInvDestColour: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
      case RenderStates::kBlendSrcAlphaSat: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
      default: return VK_BLEND_FACTOR_ONE;
    }
  }

  // The pipelines of immediate-mode batches. Before the world (sky,
  // clouds): no depth test or writes (the world is drawn over them), the GS
  // depth written so the merge takes their pixels. After it (shadows,
  // particles): depth tested against the world, nudged towards the camera,
  // no depth writes, the GS depth left as the world wrote it. Both with the
  // batch's blend when on.
  struct ImmKey {
    bool lines = false, blend = false, after_world = false;
    uint8_t src = 0, dst = 0;
  };
  VkPipeline immediate_pipeline(ImmKey k) {
    if (k.blend && opts.gs_depth && !dev->independent_blend()) k.blend = false;
    if (!k.blend) k.src = k.dst = 0;
    const bool lines = k.lines, blend = k.blend;
    const uint8_t src = k.src, dst = k.dst;
    const uint32_t key = (lines ? 1u : 0u) | (blend ? 2u : 0u) | (k.after_world ? 4u : 0u) |
                         uint32_t(src) << 4 | uint32_t(dst) << 8;
    auto it = imm_pipelines.find(key);
    if (it != imm_pipelines.end()) return it->second;
    VkPipelineShaderStageCreateInfo stages[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO},
                                                 {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vs_module;
    stages[0].pName = "main";
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fs_module;
    stages[1].pName = "main";
    VkSpecializationMapEntry sme{0, 0, sizeof(VkBool32)};
    VkSpecializationInfo spec{1, &sme, sizeof gs_depth_on, &gs_depth_on};
    stages[1].pSpecializationInfo = &spec;
    VkVertexInputBindingDescription vib{0, sizeof(GpuVertex), VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription via[5] = {
        {0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(GpuVertex, pos)},
        {1, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(GpuVertex, uv)},
        {2, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(GpuVertex, colour)},
        {3, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(GpuVertex, night)},
        {6, 0, VK_FORMAT_R8G8B8A8_SNORM, offsetof(GpuVertex, normal)},
    };
    VkPipelineVertexInputStateCreateInfo vis{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vis.vertexBindingDescriptionCount = 1;
    vis.pVertexBindingDescriptions = &vib;
    vis.vertexAttributeDescriptionCount = 5;
    vis.pVertexAttributeDescriptions = via;
    VkPipelineInputAssemblyStateCreateInfo ias{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ias.topology = lines ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vps{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vps.viewportCount = 1;
    vps.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo mss{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    mss.rasterizationSamples = samples;
    if (k.after_world) {
      rs.depthBiasEnable = VK_TRUE;
      rs.depthBiasConstantFactor = -4.0f;
      rs.depthBiasSlopeFactor = -1.0f;
    }
    VkPipelineDepthStencilStateCreateInfo dss{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    dss.depthTestEnable = k.after_world ? VK_TRUE : VK_FALSE;
    dss.depthWriteEnable = VK_FALSE;
    dss.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
    VkPipelineColorBlendAttachmentState cba[2] = {};
    cba[0].colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;
    // After the world, an integer target cannot blend and keeps its value:
    // without independentBlend those batches are not drawn (see draw()).
    cba[1].colorWriteMask = k.after_world ? 0 : cba[0].colorWriteMask;
    if (blend) {
      cba[0].blendEnable = VK_TRUE;
      cba[0].srcColorBlendFactor = blend_factor(src);
      cba[0].dstColorBlendFactor = blend_factor(dst);
      cba[0].colorBlendOp = VK_BLEND_OP_ADD;
      cba[0].srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
      cba[0].dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
      cba[0].alphaBlendOp = VK_BLEND_OP_ADD;
    }
    VkPipelineColorBlendStateCreateInfo cbs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cbs.attachmentCount = opts.gs_depth ? 2 : 1;
    cbs.pAttachments = cba;
    VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    ds.dynamicStateCount = 2;
    ds.pDynamicStates = dyn;
    VkGraphicsPipelineCreateInfo gpci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gpci.stageCount = 2;
    gpci.pStages = stages;
    gpci.pVertexInputState = &vis;
    gpci.pInputAssemblyState = &ias;
    gpci.pViewportState = &vps;
    gpci.pRasterizationState = &rs;
    gpci.pMultisampleState = &mss;
    gpci.pDepthStencilState = &dss;
    gpci.pColorBlendState = &cbs;
    gpci.pDynamicState = &ds;
    gpci.layout = layout;
    gpci.renderPass = render_pass;
    VkPipeline p = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gpci, nullptr, &p) != VK_SUCCESS) p = VK_NULL_HANDLE;
    imm_pipelines[key] = p;
    return p;
  }

  bool reserve_imm(VkDeviceSize bytes) {
    if (bytes <= imm_capacity) return true;
    free_buffer(imm);
    imm_capacity = 0;
    const VkDeviceSize size = std::max<VkDeviceSize>(bytes * 2, 64 * 1024);
    if (!make_buffer(size, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT, true, imm)) return false;
    imm_capacity = size;
    return true;
  }

  void begin() {
    finish_last();
    vkResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &bi);
  }

  bool submit_and_wait() { return submit(true); }

  bool submit(bool wait) {
    vkEndCommandBuffer(cmd);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    vkResetFences(device, 1, &fence);
    if (vkQueueSubmit(queue, 1, &si, fence) != VK_SUCCESS) return false;
    if (!wait) {
      in_flight = true;
      return true;
    }
    const bool ok = vkWaitForFences(device, 1, &fence, VK_TRUE, 10'000'000'000ull) == VK_SUCCESS;
    for (Buffer& b : staging) free_buffer(b);
    staging.clear();
    return ok;
  }
};

VulkanRenderer::VulkanRenderer(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

const VulkanRenderer::DebugViewInfo& VulkanRenderer::debug_view_info(DebugView v) {
  static const DebugViewInfo kViews[] = {
      {"final", "Final", "The game's shading."},
      {"albedo", "Albedo", "Texture times material colour, without light or fog."},
      {"texture", "Texture", "The texture alone; untextured meshes are white."},
      {"lighting", "Lighting", "The light each vertex gets: prelight for buildings, RenderWare's ambient and "
                               "directional lights for vehicles and peds."},
      {"prelight", "Prelight (day)", "The day vertex colours baked into the model (0x80 shown as white)."},
      {"night", "Prelight (night)", "The night vertex colours, where the model has them."},
      {"normals", "Normals", "Camera-space normals as colour (x red, y green, z blue)."},
      {"matcap", "Matcap", "Grey clay lit from the camera: reads shapes and normals."},
      {"uv", "UV", "Texture coordinates (fractional part) in red and green."},
      {"depth", "Depth", "Distance from the camera, white near, on a log scale."},
      {"fog", "Fog", "How much of the fog colour each pixel gets (white is all fog)."},
      {"reflection", "Reflection", "The MatFX environment map added to chrome and paint."},
      {"mips", "Mip level", "The mipmap level sampled: blue 0, cyan 1, green 2, yellow 3, red 4 and more."},
      {"draws", "Draws", "A colour per draw (each mesh of each atomic)."},
      {"pipelines", "Pipelines", "Orange buildings (prelight), cyan lit atomics (vehicles), magenta skinned peds, "
                                 "grey the rest (sky, effects)."},
      {"alpha", "Alpha", "The alpha cut-outs and blending use."},
  };
  static_assert(sizeof kViews / sizeof kViews[0] == size_t(DebugView::kCount));
  return kViews[size_t(v) < size_t(DebugView::kCount) ? size_t(v) : 0];
}

void VulkanRenderer::set_debug_view(DebugView v) {
  impl_->debug_view = size_t(v) < size_t(DebugView::kCount) ? v : DebugView::kFinal;
}
VulkanRenderer::DebugView VulkanRenderer::debug_view() const { return impl_->debug_view; }
bool VulkanRenderer::set_wireframe(bool on) {
  impl_->wireframe = on && impl_->wire_pipeline;
  return impl_->wireframe == on;
}
bool VulkanRenderer::wireframe() const { return impl_->wireframe; }
VulkanRenderer::~VulkanRenderer() = default;

std::unique_ptr<VulkanRenderer> VulkanRenderer::create(const Options& options, std::string* error) {
  auto impl = std::make_unique<Impl>();
  if (!impl->init(options, error)) return nullptr;
  return std::unique_ptr<VulkanRenderer>(new VulkanRenderer(std::move(impl)));
}

bool VulkanRenderer::render(const Guest& g, const Frame& frame, SceneCache& cache, std::vector<uint32_t>& rgba,
                            int& width, int& height, std::vector<uint32_t>* gs_depth) {
  Impl& d = *impl_;
  if (!draw(g, frame, cache, false)) return false;
  width = int(d.opts.width);
  height = int(d.opts.height);
  rgba.resize(size_t(width) * height);
  std::memcpy(rgba.data(), d.readback.mapped, rgba.size() * 4);
  if (gs_depth) {
    gs_depth->assign(rgba.size(), 0);
    if (d.gs_depth) std::memcpy(gs_depth->data(), d.gs_depth_readback.mapped, rgba.size() * 4);
  }
  return true;
}

bool VulkanRenderer::render_layer(const Guest& g, const Frame& frame, SceneCache& cache) {
  return impl_->gs_depth && draw(g, frame, cache, true);
}

uint64_t VulkanRenderer::layer_buffer() const { return uint64_t(impl_->layer.buffer); }
uint32_t VulkanRenderer::width() const { return impl_->opts.width; }
uint32_t VulkanRenderer::height() const { return impl_->opts.height; }

bool VulkanRenderer::draw(const Guest& g, const Frame& frame, SceneCache& cache, bool to_layer) {
  Impl& d = *impl_;
  const auto t0 = std::chrono::steady_clock::now();
  stats_ = Stats();
  ++d.frame;
  d.begin();  // waits for the last frame's GPU work: counted as GPU wait, not CPU
  const auto t_begun = std::chrono::steady_clock::now();
  if (to_layer) {
    // The GS backend may still be reading the last layer: drawing into the
    // targets and copying into the buffer waits for its compute work.
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(d.cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0,
                         nullptr, 0, nullptr);
  }

  // Make sure the GPU holds everything this frame draws.
  struct Draw {
    const GpuGeometry* geo;
    const GpuMesh* mesh;
    VkDescriptorSet set;
    bool alpha, textured;
    uint32_t colour;
    Mat4 world;
    uint32_t block;  // the item's data in the per-draw buffer (vec4 index)
    VkDescriptorSet env;  // the environment map, if env_coefficient > 0
    float env_coefficient;
    bool translucent;  // blended (material alpha below 255)
    float ambient;     // the material's ambient coefficient
    bool building;     // drawn by the building pipeline (its own colour formula)
    bool skinned;      // with the item's bones (a skinned geometry may be drawn rigid)
  };
  std::vector<Draw> draws;
  // Per item: ambient (w: 0 unlit, else 1 + the directional light count),
  // the rows of the matrix that turns its normals into camera space, each
  // directional light's colour and direction in the normals' space, then a
  // skinned item's bones (three columns each).
  std::vector<float> item_data;
  // The camera's rows (right, up, at), for normals in camera space.
  float cam_rows[3][3] = {};
  {
    const float* up = frame.camera.up;
    const float* at = frame.camera.at;
    const float right[3] = {at[1] * up[2] - at[2] * up[1], at[2] * up[0] - at[0] * up[2], at[0] * up[1] - at[1] * up[0]};
    for (int k = 0; k < 3; ++k) cam_rows[0][k] = right[k], cam_rows[1][k] = up[k], cam_rows[2][k] = at[k];
  }
  // The GPU copy of a raster's texture, uploading it on first use.
  auto texture = [&](uint32_t r) -> const GpuTexture* {
    const TextureEntry& te = cache.texture(g, r, d.frame);
    if (!te.ok) return nullptr;
    auto ti = d.textures.find(te.id);
    if (ti == d.textures.end()) {
      GpuTexture gt;
      if (!d.upload_texture(te.image, gt)) {
        d.free_texture(gt);
        return nullptr;
      }
      ti = d.textures.emplace(te.id, gt).first;
    }
    ti->second.last_used = d.frame;
    return &ti->second;
  };
  // Immediate-mode batches, in the game's order, unlit (the first item
  // block): those before the world (sky, clouds) ahead of the atomics,
  // those after it (shadows, particles) after the opaque atomics.
  struct ImmDraw {
    VkPipeline pipeline;
    VkDescriptorSet set;
    bool textured;
    uint32_t first_index, index_count;
    bool after_world;
    bool fogged;  // the batch's fog render state
  };
  std::vector<ImmDraw> imm_draws;
  std::vector<GpuVertex> imm_vertices;
  std::vector<uint32_t> imm_indices;
  for (const ImmediateBatch& b : frame.immediates) {
    const bool after_world = b.phase == ImmediateBatch::kWorld;
    // Drawn here: what the collector has the game skip with replace on.
    if (!immediate_taken(b)) continue;
    if (after_world && d.opts.gs_depth && !d.dev->independent_blend()) continue;
    VkDescriptorSet set = d.white.set;
    bool tex_alpha = false;
    const GpuTexture* t = b.states.raster ? texture(b.states.raster) : nullptr;
    if (t) {
      set = t->set;
      tex_alpha = t->alpha;
    }
    const bool blend = b.states.vertex_alpha || tex_alpha;
    Impl::ImmKey key;
    key.lines = b.primitive == ImmediateBatch::kLines;
    key.blend = blend;
    key.after_world = after_world;
    key.src = b.states.src_blend;
    key.dst = b.states.dest_blend;
    const VkPipeline p = d.immediate_pipeline(key);
    if (!p) continue;
    const uint32_t base = uint32_t(imm_vertices.size());
    // Shadows (the game batch's triangles) lie a hair above the ground. The
    // depth bias alone is far too small against a float depth buffer at a
    // distance, so they flickered in and out of the ground: they are also
    // moved towards the camera by a little more than the depth precision
    // there, a few centimetres plus a small share of the distance.
    const bool lift = after_world && b.source == 9 && b.primitive == ImmediateBatch::kTriangles;
    for (const ImmediateVertex& v : b.vertices) {
      GpuVertex gv{};
      std::memcpy(gv.pos, v.pos, sizeof gv.pos);
      if (lift) {
        float to[3], dist = 0.0f;
        for (int k = 0; k < 3; ++k) {
          to[k] = frame.camera.pos[k] - v.pos[k];
          dist += to[k] * to[k];
        }
        dist = std::sqrt(dist);
        if (dist > 1e-3f) {
          const float shift = std::min(0.03f + 0.002f * dist, 0.5f * dist) / dist;
          for (int k = 0; k < 3; ++k) gv.pos[k] += to[k] * shift;
        }
      }
      gv.uv[0] = v.uv[0];
      gv.uv[1] = v.uv[1];
      for (int k = 0; k < 4; ++k) gv.colour[k] = uint8_t((((v.colour >> (8 * k)) & 0xFF) + 1) >> 1);  // 0x80 is 1.0
      if (!b.states.vertex_alpha) gv.colour[3] = 0x80;
      imm_vertices.push_back(gv);
    }
    const uint32_t first = uint32_t(imm_indices.size());
    for (uint32_t i : b.indices) imm_indices.push_back(base + i);
    imm_draws.push_back({p, set, t != nullptr, first, uint32_t(b.indices.size()), after_world, b.states.fog});
  }
  // The frame's globals (kGlobalsBlock): the fog colour (w: 1 if the world
  // is fogged); the fog and far planes, the building pipeline's day/night
  // balance and night alpha weight; its ambient colour. Then the unlit
  // block (kUnlitBlock).
  {
    const float globals[12] = {frame.fog_colour[0], frame.fog_colour[1], frame.fog_colour[2], frame.fog ? 1.0f : 0.0f,
                               frame.camera.fog_plane, frame.camera.far_plane, frame.night_balance, frame.night_alpha,
                               frame.building_ambient[0], frame.building_ambient[1], frame.building_ambient[2], 0.0f};
    item_data.insert(item_data.end(), globals, globals + 12);
    const float unlit[16] = {};  // ambient w = 0: unlit
    item_data.insert(item_data.end(), unlit, unlit + 16);
  }
  for (const DrawItem& item : frame.items) {
    const AtomicInfo& a = item.atomic;
    if (!item.drawn) {  // left to the game
      ++stats_.skipped;
      continue;
    }
    const GeometryEntry& e = cache.geometry(g, a.geometry, a.pipeline, d.frame);
    if (!e.ok) {
      ++stats_.skipped;
      continue;
    }
    auto it = d.geometries.find(e.id);
    if (it == d.geometries.end()) {
      GpuGeometry gg;
      if (!d.upload_geometry(e, gg)) {
        d.free_geometry(gg);
        ++stats_.skipped;
        continue;
      }
      it = d.geometries.emplace(e.id, std::move(gg)).first;
    }
    it->second.last_used = d.frame;
    // A skinned geometry's bones put its vertices in world space. Without
    // bones it is drawn rigid, as the game's rigid pipelines draw skinned
    // geometry (the taxi in the intro cutscene, through 0xC79D18).
    const bool skinned = !item.bones.empty();
    if (skinned && !it->second.skinned) {
      ++stats_.skipped;
      continue;
    }
    const uint32_t block = uint32_t(item_data.size() / 4);
    const Lighting& l = item.lighting;
    const float head[4] = {l.ambient[0], l.ambient[1], l.ambient[2], l.lit ? float(1 + l.count) : 0.0f};
    item_data.insert(item_data.end(), head, head + 4);
    for (int r = 0; r < 3; ++r) {
      // Normals are in world space when skinned, else in the object's.
      float row[4] = {};
      for (int c = 0; c < 3; ++c)
        row[c] = skinned ? cam_rows[r][c]
                         : cam_rows[r][0] * a.world[c][0] + cam_rows[r][1] * a.world[c][1] + cam_rows[r][2] * a.world[c][2];
      item_data.insert(item_data.end(), row, row + 4);
    }
    for (int i = 0; l.lit && i < l.count; ++i) {
      // Skinned normals end up in world space; others stay in the object's,
      // so the light goes there (rows right, up, at: their dot products).
      const float* w = l.directional[i].direction;
      float dir[3];
      for (int k = 0; k < 3; ++k)
        dir[k] = skinned ? w[k] : (w[0] * a.world[k][0] + w[1] * a.world[k][1] + w[2] * a.world[k][2]) /
                                      std::max(1e-6f, a.world[k][0] * a.world[k][0] + a.world[k][1] * a.world[k][1] +
                                                          a.world[k][2] * a.world[k][2]);
      const float* c = l.directional[i].colour;
      const float light[8] = {c[0], c[1], c[2], 0, dir[0], dir[1], dir[2], 0};
      item_data.insert(item_data.end(), light, light + 8);
    }
    // The bones are kept relative to the atomic's position and the draw
    // moves them there: world coordinates are in the thousands, where a
    // float has millimetres to spare, and the weights (stored with ten bits
    // fewer by the game, and quantised again here) do not sum to exactly one.
    for (const BoneMatrix& b : item.bones)
      for (int c = 0; c < 3; ++c)
        for (int r = 0; r < 4; ++r) item_data.push_back(r == 3 ? b.m[3][c] - a.world[3][c] : b.m[r][c]);
    Mat4 world;
    if (skinned) {
      for (int k = 0; k < 4; ++k) world.at(k, k) = 1;
      for (int k = 0; k < 3; ++k) world.at(k, 3) = a.world[3][k];
    } else {
      world = world_matrix(a.world);
    }
    const auto& meshes = it->second.meshes;
    for (size_t k = 0; k < meshes.size(); ++k) {
      const GpuMesh& m = meshes[k];
      if (!m.index_count) continue;
      // The material as the game set it up for this draw, where read.
      const bool live = k < item.materials.size();
      const uint32_t raster = live ? item.materials[k].raster : m.raster;
      const uint32_t colour = live ? item.materials[k].colour : m.colour;
      VkDescriptorSet set = d.white.set;
      bool alpha = false;
      if (const GpuTexture* t = raster ? texture(raster) : nullptr) {
        set = t->set;
        alpha = t->alpha;
      }
      VkDescriptorSet env = d.white.set;
      float env_coefficient = 0;
      if (live && item.materials[k].env_raster && item.materials[k].env_coefficient > 0)
        if (const GpuTexture* t = texture(item.materials[k].env_raster)) {
          env = t->set;
          env_coefficient = item.materials[k].env_coefficient;
        }
      // Blended: a material alpha below 255, or vertex alphas below full
      // (255 in the building pipeline's formula, 128 elsewhere), as on the
      // light beams of floodlights, which fade out along the cone.
      const bool building = a.pipeline == game::sa::pipe::kBuilding || a.pipeline == game::sa::pipe::kBuilding2;
      const bool vertex_alpha = m.vertex_colours && m.min_alpha < (building ? 0xFF : 0x80);
      const bool translucent = ((colour >> 24) < 0xFF || vertex_alpha) && d.blend_pipeline;
      draws.push_back({&it->second, &m, set, alpha, raster != 0, colour, world, block, env, env_coefficient,
                       translucent, live ? item.materials[k].ambient : 1.0f,
                       a.pipeline == game::sa::pipe::kBuilding || a.pipeline == game::sa::pipe::kBuilding2, skinned});
    }
  }
  // The per-draw data: the frame before is done with the buffer (begin waited).
  if (!item_data.empty()) {
    if (!d.reserve_items(item_data.size() / 4)) {
      stats_.skipped += uint32_t(draws.size());
      draws.clear();
    } else {
      std::memcpy(d.items.mapped, item_data.data(), item_data.size() * 4);
    }
  }
  const VkDeviceSize imm_vbytes = imm_vertices.size() * sizeof(GpuVertex);
  if (!imm_draws.empty()) {
    if (!d.reserve_imm(imm_vbytes + imm_indices.size() * 4)) {
      imm_draws.clear();
    } else {
      std::memcpy(d.imm.mapped, imm_vertices.data(), imm_vbytes);
      std::memcpy(static_cast<uint8_t*>(d.imm.mapped) + imm_vbytes, imm_indices.data(), imm_indices.size() * 4);
    }
  }
  // Uploads before drawing.
  VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  mb.dstAccessMask = VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDEX_READ_BIT;
  vkCmdPipelineBarrier(d.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT, 0, 1, &mb, 0,
                       nullptr, 0, nullptr);
  // Opaque meshes first, then those whose texture has transparent texels.
  // Translucent ones last, in the game's order.
  std::stable_sort(draws.begin(), draws.end(), [](const Draw& x, const Draw& y) {
    return std::pair(x.translucent, x.alpha) < std::pair(y.translucent, y.alpha);
  });

  VkClearValue clears[4] = {};
  clears[0].color = {{0.55f, 0.65f, 0.80f, 1.0f}};
  clears[1].depthStencil = {1.0f, 0};
  clears[2].color = clears[0].color;
  clears[d.samples != VK_SAMPLE_COUNT_1_BIT ? 3 : 2].color.uint32[0] = 0;  // GS depth: nothing drawn
  VkRenderPassBeginInfo rpbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
  rpbi.renderPass = d.render_pass;
  rpbi.framebuffer = d.framebuffer;
  rpbi.renderArea = {{0, 0}, {d.opts.width, d.opts.height}};
  rpbi.clearValueCount = 4;
  rpbi.pClearValues = clears;
  vkCmdBeginRenderPass(d.cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
  vkCmdBindDescriptorSets(d.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, d.layout, 1, 1, &d.item_set, 0, nullptr);
  VkViewport vp{0, 0, float(d.opts.width), float(d.opts.height), 0, 1};
  VkRect2D sc{{0, 0}, {d.opts.width, d.opts.height}};
  vkCmdSetViewport(d.cmd, 0, 1, &vp);
  vkCmdSetScissor(d.cmd, 0, 1, &sc);
  if (frame.has_camera) {
    const Mat4 vp_m = view_projection(frame.camera);
    const GpuGeometry* bound = nullptr;
    VkDescriptorSet bound_set = VK_NULL_HANDLE;
    VkDescriptorSet bound_env = d.white.set;
    vkCmdBindDescriptorSets(d.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, d.layout, 2, 1, &bound_env, 0, nullptr);
    VkPipeline bound_pipeline = VK_NULL_HANDLE;
    // Immediate-mode batches before (false) or after (true) the world.
    auto draw_immediates = [&](bool after_world) {
      bool any = false;
      for (const ImmDraw& dr : imm_draws) any |= dr.after_world == after_world;
      if (!any) return;
      const VkDeviceSize zero = 0;
      vkCmdBindVertexBuffers(d.cmd, 0, 1, &d.imm.buffer, &zero);
      vkCmdBindIndexBuffer(d.cmd, d.imm.buffer, imm_vbytes, VK_INDEX_TYPE_UINT32);
      bound = nullptr;
      for (const ImmDraw& dr : imm_draws) {
        if (dr.after_world != after_world) continue;
        if (dr.pipeline != bound_pipeline) {
          vkCmdBindPipeline(d.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, dr.pipeline);
          bound_pipeline = dr.pipeline;
        }
        if (dr.set != bound_set) {
          vkCmdBindDescriptorSets(d.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, d.layout, 0, 1, &dr.set, 0, nullptr);
          bound_set = dr.set;
        }
        PushConstants pc{};
        std::memcpy(pc.mvp, vp_m.m, sizeof pc.mvp);
        for (int k = 0; k < 4; ++k) pc.material[k] = 1.0f;
        pc.flags[0] = 1.0f;
        pc.flags[1] = dr.textured ? 1.0f : 0.0f;
        pc.flags[3] = float(kUnlitBlock);
        pc.depth[0] = frame.camera.z_scale;
        pc.depth[1] = frame.camera.z_shift;
        pc.depth[3] = 1.0f;
        pc.fog[0] = dr.fogged ? 1.0f : 0.0f;
        pc.fog[3] = float(d.debug_view);
        vkCmdPushConstants(d.cmd, d.layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc,
                           &pc);
        vkCmdDrawIndexed(d.cmd, dr.index_count, 1, dr.first_index, 0, 0);
        ++stats_.draws;
      }
    };
    draw_immediates(false);
    bound = nullptr;
    // How a draw is drawn: opaque; cut out (a texture with transparent
    // texels: blended, writing depth where alpha is at least one half);
    // the cut-out meshes' fringe (blended, the texels below one half,
    // without depth writes); translucent (blended, no depth writes).
    enum class Pass { kOpaque, kCutout, kFringe, kTranslucent };
    auto draw_one = [&](const Draw& dr, Pass pass) {
      const bool skinned = dr.skinned;
      VkPipeline want = skinned ? d.skin_pipeline : d.pipeline;
      if (pass == Pass::kCutout && d.cutout_pipeline) want = skinned ? d.cutout_skin_pipeline : d.cutout_pipeline;
      if (pass == Pass::kFringe || pass == Pass::kTranslucent) want = skinned ? d.blend_skin_pipeline : d.blend_pipeline;
      if (d.wireframe) want = skinned ? d.wire_skin_pipeline : d.wire_pipeline;
      if (want != bound_pipeline) {
        vkCmdBindPipeline(d.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, want);
        bound_pipeline = want;
      }
      if (dr.geo != bound) {
        const VkBuffer bufs[2] = {dr.geo->vertices.buffer, dr.geo->vertices.buffer};
        const VkDeviceSize offs[2] = {0, dr.geo->skin_offset};
        vkCmdBindVertexBuffers(d.cmd, 0, dr.geo->skinned ? 2 : 1, bufs, offs);
        vkCmdBindIndexBuffer(d.cmd, dr.geo->indices.buffer, 0, VK_INDEX_TYPE_UINT32);
        bound = dr.geo;
      }
      if (dr.env_coefficient > 0 && dr.env != bound_env) {
        vkCmdBindDescriptorSets(d.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, d.layout, 2, 1, &dr.env, 0, nullptr);
        bound_env = dr.env;
      }
      if (dr.set != bound_set) {
        vkCmdBindDescriptorSets(d.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, d.layout, 0, 1, &dr.set, 0, nullptr);
        bound_set = dr.set;
      }
      PushConstants pc;
      const Mat4 mvp = mul(vp_m, dr.world);
      std::memcpy(pc.mvp, mvp.m, sizeof pc.mvp);
      for (int k = 0; k < 4; ++k) pc.material[k] = float((dr.colour >> (8 * k)) & 0xFF) / 255.0f;
      pc.flags[0] = dr.mesh->vertex_colours ? 1.0f : 0.0f;
      pc.flags[1] = dr.textured ? 1.0f : 0.0f;
      // Alpha test: keep alpha >= z when positive, alpha < -z when negative.
      pc.flags[2] = !dr.alpha || pass == Pass::kTranslucent ? 0.0f : pass == Pass::kFringe ? -0.5f : 0.5f;
      pc.flags[3] = float(dr.block);
      pc.depth[0] = frame.camera.z_scale;
      pc.depth[1] = frame.camera.z_shift;
      pc.depth[2] = dr.env_coefficient;
      pc.depth[3] = dr.ambient;
      pc.fog[0] = frame.fog ? 1.0f : 0.0f;
      pc.fog[1] = dr.building && dr.mesh->vertex_colours ? 1.0f : 0.0f;
      pc.fog[2] = dr.mesh->night_colours ? 1.0f : 0.0f;
      pc.fog[3] = float(d.debug_view);
      vkCmdPushConstants(d.cmd, d.layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, &pc);
      vkCmdDrawIndexed(d.cmd, dr.mesh->index_count, 1, dr.mesh->first_index, dr.mesh->vertex_offset, 0);
      ++stats_.draws;
      stats_.triangles += dr.mesh->index_count / 3;
    };
    // The draws are sorted opaque, cut out, translucent. The fringes go
    // after every cut-out mesh has written its depth, then the batches
    // after the world point, then translucent meshes.
    bool after_drawn = false;
    auto finish_world = [&] {
      if (after_drawn) return;
      after_drawn = true;
      if (d.cutout_pipeline)
        for (const Draw& dr : draws)
          if (dr.alpha && !dr.translucent) draw_one(dr, Pass::kFringe);
      draw_immediates(true);
      bound = nullptr;
      bound_pipeline = VK_NULL_HANDLE;
    };
    for (const Draw& dr : draws) {
      if (dr.translucent) finish_world();
      draw_one(dr, dr.translucent ? Pass::kTranslucent : dr.alpha ? Pass::kCutout : Pass::kOpaque);
    }
    finish_world();
  }
  vkCmdEndRenderPass(d.cmd);
  VkBufferImageCopy copy{};
  copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  copy.imageExtent = {d.opts.width, d.opts.height, 1};
  const VkDeviceSize plane = VkDeviceSize(d.opts.width) * d.opts.height * 4;
  bool ok;
  const auto t1 = std::chrono::steady_clock::now();
  if (to_layer) {
    // Colour, then depth, into the layer buffer, for the GS backend's
    // compute shaders; queue order and the barrier below hand it over.
    vkCmdCopyImageToBuffer(d.cmd, d.resolve, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d.layer.buffer, 1, &copy);
    copy.bufferOffset = plane;
    vkCmdCopyImageToBuffer(d.cmd, d.gs_depth, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d.layer.buffer, 1, &copy);
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(d.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0,
                         nullptr, 0, nullptr);
    ok = d.submit(false);
  } else {
    vkCmdCopyImageToBuffer(d.cmd, d.resolve, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d.readback.buffer, 1, &copy);
    if (d.gs_depth)
      vkCmdCopyImageToBuffer(d.cmd, d.gs_depth, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d.gs_depth_readback.buffer, 1,
                             &copy);
    VkMemoryBarrier hb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    hb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    hb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(d.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &hb, 0, nullptr, 0,
                         nullptr);
    ok = d.submit(true);
  }
  const auto t2 = std::chrono::steady_clock::now();

  // Free what has not been drawn for a while: nothing the frame in flight
  // uses, since it was all used in this frame.
  if (d.frame > kKeepFrames) {
    const uint64_t cut = d.frame - kKeepFrames;
    for (auto it = d.geometries.begin(); it != d.geometries.end();) {
      if (it->second.last_used < cut) {
        d.free_geometry(it->second);
        it = d.geometries.erase(it);
      } else {
        ++it;
      }
    }
    for (auto it = d.textures.begin(); it != d.textures.end();) {
      if (it->second.last_used < cut) {
        d.free_texture(it->second);
        it = d.textures.erase(it);
      } else {
        ++it;
      }
    }
    cache.evict_unused_since(cut);
  }
  stats_.geometries = uint32_t(d.geometries.size());
  stats_.textures = uint32_t(d.textures.size());
  stats_.cpu_ms = std::chrono::duration<double, std::milli>(t1 - t_begun).count();
  stats_.gpu_wait_ms = std::chrono::duration<double, std::milli>((t_begun - t0) + (t2 - t1)).count();
  return ok;
}

}  // namespace ballas::hlr
