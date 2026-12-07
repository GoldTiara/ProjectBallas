// SPDX-License-Identifier: GPL-3.0-or-later
//
// ballas-hlr-export: decodes the atomics of a --trace-frame capture with the
// high-level renderer's data bridge and writes them as a Wavefront OBJ scene
// with TGA textures, to check the decoders by eye in any 3D viewer.
//
// The output is derived from the game: write it under build/ and never
// commit or share it.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "common/file.h"
#include "game/sa_engine.h"
#include "hlr/atomic.h"
#include "hlr/camera.h"
#include "hlr/frame.h"
#include "hlr/vulkan/hlr_vulkan.h"
#include "hlr/guest.h"
#include "hlr/ps2_geometry.h"
#include "hlr/skin.h"
#include "hlr/ps2_texture.h"

using namespace ballas;


namespace {

constexpr const char* kUsage =
    "usage: ballas-hlr-export <capture-dir> <out-dir> [--atomic <addr>]... [--limit <n>]\n"
    "                         [--render <width>x<height> [--gs-depth]]\n"
    "  Without --atomic, exports every atomic the capture drew. --render also draws them\n"
    "  through the game's camera with the Vulkan renderer into <out-dir>/render.ppm;\n"
    "  --gs-depth renders as for merging into the PS2 frame (no MSAA) and also writes the\n"
    "  GS depth of every pixel into <out-dir>/render.z (32-bit little-endian).\n";

bool write_text(const std::string& path, const std::string& text) {
  FILE* f = std::fopen(path.c_str(), "wb");
  if (!f) return false;
  const bool ok = std::fwrite(text.data(), 1, text.size(), f) == text.size();
  return std::fclose(f) == 0 && ok;
}

bool write_tga(const std::string& path, const hlr::Image& img) {
  FILE* f = std::fopen(path.c_str(), "wb");
  if (!f) return false;
  uint8_t h[18] = {};
  h[2] = 2;  // uncompressed true colour
  h[12] = uint8_t(img.width), h[13] = uint8_t(img.width >> 8);
  h[14] = uint8_t(img.height), h[15] = uint8_t(img.height >> 8);
  h[16] = 32;
  h[17] = 0x28;  // 8 alpha bits, top-left origin
  std::fwrite(h, 1, sizeof h, f);
  std::vector<uint8_t> row(img.width * 4);
  for (uint32_t y = 0; y < img.height; ++y) {
    for (uint32_t x = 0; x < img.width; ++x) {
      const uint32_t c = img.rgba[size_t(y) * img.width + x];
      row[4 * x + 0] = uint8_t(c >> 16), row[4 * x + 1] = uint8_t(c >> 8);
      row[4 * x + 2] = uint8_t(c), row[4 * x + 3] = uint8_t(c >> 24);
    }
    std::fwrite(row.data(), 1, row.size(), f);
  }
  return std::fclose(f) == 0;
}

std::string hex(uint32_t v) {
  char b[16];
  std::snprintf(b, sizeof b, "%08x", v);
  return b;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) { std::fputs(kUsage, stderr); return 2; }
  const std::string cap = argv[1], out = argv[2];
  std::vector<uint32_t> atomics;
  size_t limit = ~size_t(0);
  unsigned render_w = 0, render_h = 0;
  bool gs_depth = false;
  for (int i = 3; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--atomic" && i + 1 < argc) atomics.push_back(uint32_t(std::strtoul(argv[++i], nullptr, 0)));
    else if (a == "--gs-depth") gs_depth = true;
    else if (a == "--limit" && i + 1 < argc) limit = std::strtoul(argv[++i], nullptr, 0);
    else if (a == "--render" && i + 1 < argc) {
      if (std::sscanf(argv[++i], "%ux%u", &render_w, &render_h) != 2) { std::fputs(kUsage, stderr); return 2; }
    }
    else { std::fputs(kUsage, stderr); return 2; }
  }

  std::error_code ec;
  std::filesystem::create_directories(out, ec);
  std::vector<uint8_t> ram;
  if (!read_whole_file(cap + "/ram.bin", ram)) { std::fprintf(stderr, "cannot read %s/ram.bin\n", cap.c_str()); return 1; }
  const hlr::Guest g(ram.data(), uint32_t(ram.size()));

  if (atomics.empty()) {
    std::vector<uint8_t> calls;
    if (!read_whole_file(cap + "/calls.bin", calls)) { std::fprintf(stderr, "cannot read %s/calls.bin\n", cap.c_str()); return 1; }
    std::set<uint32_t> seen;
    for (size_t i = 0; i + 28 <= calls.size(); i += 28) {
      uint32_t r[7];
      std::memcpy(r, &calls[i], 28);
      if (r[0] != game::sa::fn::kPipelineExecute) continue;
      hlr::AtomicInfo info;
      std::string err;
      if (hlr::read_atomic(g, r[4], info, err) && seen.insert(r[4]).second) atomics.push_back(r[4]);
    }
  }
  if (atomics.size() > limit) atomics.resize(limit);

  std::string obj = "mtllib scene.mtl\n", mtl;
  std::set<std::string> materials;
  std::map<uint32_t, bool> textures;  // raster -> decoded
  hlr::TextureDecoder tex;
  size_t vbase = 1, ok = 0, failed = 0, tris = 0, tex_failed = 0;
  char line[256];

  for (uint32_t a : atomics) {
    hlr::AtomicInfo info;
    std::string err;
    std::vector<hlr::GeometryMesh> meshes;
    if (!hlr::read_atomic(g, a, info, err) ||
        !hlr::decode_geometry(g, info.geometry, hlr::position_scale(info.pipeline), meshes, err)) {
      std::printf("atomic %08x: %s\n", a, err.c_str());
      ++failed;
      continue;
    }
    // A skinned atomic: put its vertices where its bones are.
    std::vector<hlr::BoneMatrix> bones;
    const bool skinned = info.pipeline == game::sa::pipe::kSkinPed && hlr::read_skin_bones(g, a, bones, err);
    // Check the decoded positions against the atomic's bounding sphere.
    float worst = 0;
    for (const auto& m : meshes)
      for (const auto& v : m.mesh.vertices) {
        float d2 = 0;
        for (int k = 0; k < 3; ++k) d2 += (v.pos[k] - info.sphere[k]) * (v.pos[k] - info.sphere[k]);
        worst = std::max(worst, d2);
      }
    if (worst > (info.sphere[3] * 1.05f + 0.5f) * (info.sphere[3] * 1.05f + 0.5f))
      std::printf("atomic %08x: vertices outside the bounding sphere (radius %.1f, pipeline %08x)\n", a,
                  info.sphere[3], info.pipeline);
    ++ok;
    obj += "o atomic_" + hex(a) + "\n";
    for (const auto& m : meshes) {
      const uint32_t texture = g.u32(m.material + game::sa::off::kMaterialTexture);
      const uint32_t raster = texture ? g.u32(texture + game::sa::off::kTextureRaster) : 0;
      std::string name = "untextured";
      if (raster) {
        auto it = textures.find(raster);
        if (it == textures.end()) {
          hlr::Image img;
          std::string terr;
          bool good = tex.decode(g, raster, img, terr) && write_tga(out + "/tex_" + hex(raster) + ".tga", img);
          if (!good) {
            std::printf("raster %08x: %s\n", raster, terr.c_str());
            ++tex_failed;
          }
          it = textures.emplace(raster, good).first;
        }
        if (it->second) name = "tex_" + hex(raster);
      }
      if (materials.insert(name).second) {
        mtl += "newmtl " + name + "\nKd 1 1 1\n";
        if (name != "untextured") mtl += "map_Kd " + name + ".tga\nmap_d " + name + ".tga\n";
      }
      obj += "usemtl " + name + "\n";
      for (const auto& v : m.mesh.vertices) {
        float w[3] = {0, 0, 0};
        if (skinned) {
          // Relative to the atomic's position, and with the weights made to
          // sum to one (see the high-level renderer).
          float total = 0;
          for (int k = 0; k < 4; ++k) {
            if (v.weights[k] == 0 || v.bones[k] >= bones.size()) continue;
            float q[3];
            hlr::transform_point(bones[v.bones[k]], v.pos, q);
            for (int c = 0; c < 3; ++c) w[c] += v.weights[k] * (q[c] - info.world[3][c]);
            total += v.weights[k];
          }
          for (int c = 0; c < 3; ++c) w[c] = (total > 0 ? w[c] / total : 0) + info.world[3][c];
        } else {
          for (int c = 0; c < 3; ++c)
            w[c] = v.pos[0] * info.world[0][c] + v.pos[1] * info.world[1][c] + v.pos[2] * info.world[2][c] +
                   info.world[3][c];
        }
        std::snprintf(line, sizeof line, "v %.4f %.4f %.4f\nvt %.5f %.5f\n", w[0], w[1], w[2], v.uv[0],
                      1.0f - v.uv[1]);
        obj += line;
      }
      for (size_t i = 0; i + 2 < m.mesh.indices.size(); i += 3) {
        const size_t x = vbase + m.mesh.indices[i], y = vbase + m.mesh.indices[i + 1],
                     z = vbase + m.mesh.indices[i + 2];
        std::snprintf(line, sizeof line, "f %zu/%zu %zu/%zu %zu/%zu\n", x, x, y, y, z, z);
        obj += line;
      }
      vbase += m.mesh.vertices.size();
      tris += m.mesh.indices.size() / 3;
    }
  }

  // The game's camera, for tools/frame-trace/render_blender.py.
  hlr::CameraInfo cam;
  std::string cerr;
  if (hlr::read_camera(g, 0, cam, cerr)) {
    std::snprintf(line, sizeof line,
                  "up %g %g %g\nat %g %g %g\npos %g %g %g\nview_window %g %g\nnear %g\nfar %g\nfog %g\n",
                  cam.up[0], cam.up[1], cam.up[2], cam.at[0], cam.at[1], cam.at[2], cam.pos[0], cam.pos[1],
                  cam.pos[2], cam.view_window[0], cam.view_window[1], cam.near_plane, cam.far_plane, cam.fog_plane);
    write_text(out + "/camera.txt", line);
  } else {
    std::printf("camera: %s\n", cerr.c_str());
  }

  if (!write_text(out + "/scene.obj", obj) || !write_text(out + "/scene.mtl", mtl)) {
    std::fprintf(stderr, "cannot write into %s\n", out.c_str());
    return 1;
  }
  if (render_w && render_h) {
    // The same atomics in the order the game drew them, through its camera.
    hlr::Frame frame;
    frame.number = 1;
    std::string err;
    frame.has_camera = hlr::read_camera(g, 0, frame.camera, err);
    for (uint32_t a : atomics) {
      hlr::DrawItem item;
      if (hlr::read_draw_item(g, a, game::sa::var::kGp, item)) frame.items.push_back(std::move(item));
    }
    hlr::VulkanRenderer::Options opts;
    opts.width = render_w;
    opts.height = render_h;
    opts.gs_depth = gs_depth;
    auto renderer = hlr::VulkanRenderer::create(opts, &err);
    if (!renderer) {
      std::fprintf(stderr, "no renderer: %s\n", err.c_str());
      return 1;
    }
    hlr::SceneCache cache;
    std::vector<uint32_t> rgba, depth;
    int w = 0, h = 0;
    if (!renderer->render(g, frame, cache, rgba, w, h, gs_depth ? &depth : nullptr)) {
      std::fprintf(stderr, "render failed\n");
      return 1;
    }
    const auto& st = renderer->stats();
    std::printf("rendered %u draws, %u triangles (%u skipped) in %.1f ms CPU + %.1f ms GPU\n", st.draws,
                st.triangles, st.skipped, st.cpu_ms, st.gpu_wait_ms);
    if (FILE* f = std::fopen((out + "/render.ppm").c_str(), "wb")) {
      std::fprintf(f, "P6\n%d %d\n255\n", w, h);
      for (uint32_t c : rgba) {
        const uint8_t px[3] = {uint8_t(c), uint8_t(c >> 8), uint8_t(c >> 16)};
        std::fwrite(px, 1, 3, f);
      }
      std::fclose(f);
    }
    if (gs_depth && !write_text(out + "/render.z", std::string(reinterpret_cast<const char*>(depth.data()), depth.size() * 4))) {
      std::fprintf(stderr, "cannot write render.z\n");
      return 1;
    }
  }
  std::printf("%zu atomics exported (%zu triangles), %zu failed; %zu textures, %zu failed\n", ok, tris, failed,
              textures.size(), tex_failed);
  return failed || tex_failed ? 1 : 0;
}
