// SPDX-License-Identifier: GPL-3.0-or-later
//
// ballas: runs the game from the user's own disc image.
//
//   ballas [game.iso] [options]
//
// Without a disc image on the command line it opens the launcher, where the
// user picks the ISO and changes settings, fixes and mods (--no-launcher uses
// the ISO from the settings instead). Settings come from the settings file
// (see docs/MODS.md); command-line options override them for one run.
//
// Phase 2 (minimal runtime): the main executable is loaded into emulated
// RDRAM and started under the HLE kernel. Code runs through the recompiled
// functions when the build includes them, otherwise through the interpreter.
#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "common/pad_script.h"
#include "common/versions.h"
#include "config/fixes.h"
#include "config/settings.h"
#include "devmenu/dev_menu.h"
#include "devmenu/perf_overlay.h"
#include "ee/kernel.h"
#include "gs/vulkan/gs_vulkan.h"
#include "host/audio_out.h"
#include "host/display.h"
#include "iop/audio_driver.h"
#include "game/disc.h"
#include "game/dev_tools.h"
#include "game/frame_trace.h"
#include "game/game_catalog.h"
#include "game/script_bridge.h"
#include "gpu/vulkan_device.h"
#include "hlr/frame.h"
#include "hlr/pc_textures.h"
#include "hlr/vulkan/hlr_vulkan.h"
#include "game/patches.h"
#include "game/widescreen.h"
#include "game/draw_distance.h"
#include "game/player_view.h"
#include "iop/hle_servers.h"
#include "iop/pad.h"
#include "input/pc_controls.h"
#include "launcher/model.h"
#include "launcher/ui.h"
#include "mods/mods.h"
#include "perf/perf_monitor.h"
#include "runtime/context.h"
#include "runtime/dispatch.h"
#include "vu/vu_micro.h"

using namespace ballas;

#ifdef BALLAS_HAVE_GENERATED
void ballas_recomp_register();
#endif
#ifdef BALLAS_HAVE_VU1
void ballas_vu1_register();
#endif

namespace {
// SIGUSR1 prints where the EE is, for diagnosing hangs (kill -USR1 <pid>).
Context* g_ctx = nullptr;
ee::Kernel* g_kernel = nullptr;
void dump_state(int) {
  if (!g_ctx) return;
  const Context& c = *g_ctx;
  std::fprintf(stderr, "[ballas] pc=%08x ra=%08x sp=%08x v0=%08x a0=%08x a1=%08x\n", c.pc, c.gpr[31].uw[0],
               c.gpr[29].uw[0], c.gpr[2].uw[0], c.gpr[4].uw[0], c.gpr[5].uw[0]);
  for (int r = 0; r < 32; r += 8) {
    std::fprintf(stderr, "[ballas]");
    for (int k = r; k < r + 8; ++k) std::fprintf(stderr, " r%d=%08x", k, c.gpr[k].uw[0]);
    std::fprintf(stderr, "\n");
  }
  std::fprintf(stderr, "[ballas] overlay %u loaded\n", rt::loaded_overlay(*g_ctx));
  if (g_kernel) {
    g_kernel->dump_threads();
    const auto& gs = g_kernel->gs();
    std::fprintf(stderr, "[gs] %llu prims, %llu pixels, %llu transfers; PMODE %llx DISPFB1 %llx DISPLAY1 %llx DISPFB2 %llx\n",
                 (unsigned long long)gs.stats().prims, (unsigned long long)gs.stats().pixels,
                 (unsigned long long)gs.stats().transfers, (unsigned long long)gs.priv(gs::kPmode),
                 (unsigned long long)gs.priv(gs::kDispfb1), (unsigned long long)gs.priv(gs::kDisplay1),
                 (unsigned long long)gs.priv(gs::kDispfb2));
  }
}
}  // namespace

constexpr const char* kUsage =
    "usage: ballas [game.iso] [--no-launcher] [--config <file>] [--fix <id>=on|off] [--list-fixes] [--mods-dir <dir>] [--list-mods]\n"
    "              [--trace-syscalls] [--trace-sif] [--play-movies] [--headless] [--no-audio] [--memcard <dir>|--no-memcard] [--audio-wav <file>]\n"
    "              [--gs vulkan|software] [--scale 1-4] [--aa|--no-aa] [--draw-distance 100-300] [--pc-textures <dir>] [--ps2-colour] [--ps2-radiosity] [--dump-frames <dir> [--dump-every <vblanks>] [--dump-from <vblank>]]\n"
    "              [--pad-script <first>-<last>:<inputs>,...]\n"
    "              [--vu-capture <dir>] [--vu-check] [--vu-interp] [--stats] [--no-realtime] [--deterministic]\n"
    "              [--trace-frame <vblank>[+<count>] <dir>] [--dump-ram <vblank>,... <dir>] [--hlr] [--hlr-view] [--hlr-ab]\n"
    "              [--dev <vblank>:<command>]... [--hlr-debug <view>] [--hlr-wireframe] [--perf off|fps|compact|full]\n";

namespace {

void list_fixes(const config::Settings& settings) {
  for (const config::FixInfo& f : config::fixes())
    std::printf("%-22s %-3s  %-11s  %s\n    %s\n", std::string(f.id).c_str(), settings.fix(f.id) ? "on" : "off",
                std::string(config::fix_kind_name(f.kind)).c_str(), std::string(f.title).c_str(),
                std::string(f.description).c_str());
}

void list_mods(const std::string& dir, const mods::Scan& scan, const config::Settings& settings) {
  std::printf("mods folder: %s\n", dir.c_str());
  for (const mods::Manifest& m : scan.mods) {
    const bool on = std::find(settings.mods.begin(), settings.mods.end(), m.id) != settings.mods.end();
    std::printf("  %-24s %-3s  %s %s%s%s\n", m.id.c_str(), on ? "on" : "off", m.name.c_str(), m.version.c_str(),
                m.author.empty() ? "" : " by ", m.author.c_str());
  }
  for (const std::string& e : scan.errors) std::printf("  (skipped) %s\n", e.c_str());
  if (scan.mods.empty() && scan.errors.empty()) std::printf("  no mods installed\n");
}

}  // namespace

int main(int argc, char** argv) {
  // Settings file first: the command line overrides it.
  std::string settings_path = config::default_settings_path();
  for (int i = 1; i + 1 < argc; ++i)
    if (std::strcmp(argv[i], "--config") == 0) settings_path = argv[i + 1];
  config::Settings settings;
  {
    config::Ini ini;
    std::string serr;
    if (!config::load_settings(settings_path, settings, ini, &serr)) {
      std::fprintf(stderr, "error: %s\n", serr.c_str());
      return 2;
    }
  }
  std::string mods_dir = config::default_mods_dir();
  bool want_list_fixes = false, want_list_mods = false, no_launcher = false;
  // Options that override settings, applied after the launcher (if any) so
  // they are never saved.
  std::vector<std::pair<std::string, bool>> fix_overrides;
  std::string renderer_override;
  int scale_override = 0;
  int draw_distance_override = 0;  // --draw-distance: percent of the game's own
  std::string pc_textures_override;  // --pc-textures: the PC game folder
  int aa_override = -1;
  std::string perf_override;  // --perf: the performance overlay's mode

  std::string iso;
  bool trace = false, trace_sif = false;
  std::string frame_dir;
  std::string trace_dir;
  uint64_t trace_first = 0, trace_count = 2;
  int frame_every = 30;
  uint64_t frame_from = 0;  // --dump-from: first vblank to dump; files are then named by vblank
  std::string pad_script_text;
  std::vector<uint64_t> ram_dump_at;  // --dump-ram: vblanks to write main memory at
  std::string ram_dump_dir;
  std::string vu_capture;
  bool vu_check = false, vu_interp = false, print_stats = false, realtime = true, deterministic = false;
  bool headless = false;
  bool hlr_on = false, hlr_view = false;  // high-level renderer (experimental), and whether the window shows it
  std::string hlr_debug;        // --hlr-debug <view>: a developer view of the high-level renderer
  bool hlr_wireframe = false;   // --hlr-wireframe
  bool hlr_ab = false;  // --hlr-ab: the world alternates between the renderers every --dump-every vblanks
  bool no_audio = false;
  std::string audio_wav;
  // The memory card's folder: the default one, except in deterministic runs
  // (which start without saves unless --memcard names one).
  std::string memcard_dir;
  bool memcard_set = false;
  // --dev <vblank>:<command>: developer menu commands run at a given vblank
  // (the menu's console language; see game/dev_tools.h).
  std::vector<std::pair<uint64_t, std::string>> dev_commands;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--trace-syscalls") trace = true;
    else if (a == "--trace-sif") trace_sif = true;
    else if (a == "--play-movies") fix_overrides.emplace_back(config::fix_id::kSkipMovies, false);
    else if (a == "--headless") headless = true;
    else if (a == "--hlr") hlr_on = true;
    else if (a == "--hlr-view") hlr_on = hlr_view = true;
    else if (a == "--hlr-ab") hlr_on = hlr_ab = true;
    else if (a == "--hlr-debug" && i + 1 < argc) hlr_on = true, hlr_debug = argv[++i];
    else if (a == "--hlr-wireframe") hlr_on = hlr_wireframe = true;
    else if (a == "--no-audio") no_audio = true;
    else if (a == "--memcard" && i + 1 < argc) memcard_dir = argv[++i], memcard_set = true;
    else if (a == "--no-memcard") memcard_dir.clear(), memcard_set = true;
    else if (a == "--ps2-colour") fix_overrides.emplace_back(config::fix_id::kFullColour, false);
    else if (a == "--ps2-radiosity") fix_overrides.emplace_back(config::fix_id::kRemoveRadiosityHalo, false);
    else if (a == "--audio-wav" && i + 1 < argc) audio_wav = argv[++i];
    else if (a == "--gs" && i + 1 < argc) renderer_override = argv[++i];
    else if (a == "--scale" && i + 1 < argc) scale_override = std::clamp(std::atoi(argv[++i]), 1, 4);
    else if (a == "--draw-distance" && i + 1 < argc) draw_distance_override = std::clamp(std::atoi(argv[++i]), 100, 300);
    else if (a == "--pc-textures" && i + 1 < argc) pc_textures_override = argv[++i];
    else if (a == "--aa") aa_override = 1;
    else if (a == "--no-aa") aa_override = 0;
    else if (a == "--no-launcher") no_launcher = true;
    else if (a == "--config" && i + 1 < argc) ++i;  // read above
    else if (a == "--fix" && i + 1 < argc) {
      const std::string spec = argv[++i];
      const size_t eq = spec.find('=');
      const std::string id = spec.substr(0, eq), val = eq == std::string::npos ? "on" : spec.substr(eq + 1);
      if (!config::find_fix(id) || (val != "on" && val != "off")) {
        std::fprintf(stderr, "error: --fix %s: expected <id>=on|off with an id from --list-fixes\n", spec.c_str());
        return 2;
      }
      fix_overrides.emplace_back(id, val == "on");
    }
    else if (a == "--list-fixes") want_list_fixes = true;
    else if (a == "--mods-dir" && i + 1 < argc) mods_dir = argv[++i];
    else if (a == "--list-mods") want_list_mods = true;
    else if (a == "--dump-frames" && i + 1 < argc) frame_dir = argv[++i];
    else if (a == "--dump-every" && i + 1 < argc) frame_every = std::atoi(argv[++i]);
    else if (a == "--dump-from" && i + 1 < argc) frame_from = std::strtoull(argv[++i], nullptr, 10);
    else if (a == "--trace-frame" && i + 2 < argc) {
      const std::string when = argv[++i];
      trace_first = std::strtoull(when.c_str(), nullptr, 10);
      if (const size_t plus = when.find('+'); plus != std::string::npos)
        trace_count = std::strtoull(when.c_str() + plus + 1, nullptr, 10);
      trace_dir = argv[++i];
    }
    else if (a == "--pad-script" && i + 1 < argc) pad_script_text = argv[++i];
    else if (a == "--dev" && i + 1 < argc) {
      const std::string spec = argv[++i];
      const size_t colon = spec.find(':');
      if (colon == std::string::npos || colon == 0) {
        std::fprintf(stderr, "error: --dev %s: expected <vblank>:<command>\n", spec.c_str());
        return 2;
      }
      dev_commands.emplace_back(std::strtoull(spec.c_str(), nullptr, 10), spec.substr(colon + 1));
    }
    else if (a == "--dump-ram" && i + 2 < argc) {
      for (const char* p = argv[++i]; *p;) {
        char* end = nullptr;
        ram_dump_at.push_back(std::strtoull(p, &end, 10));
        p = *end == ',' ? end + 1 : end + std::strlen(end);
      }
      ram_dump_dir = argv[++i];
    }
    else if (a == "--vu-capture" && i + 1 < argc) vu_capture = argv[++i];
    else if (a == "--vu-check") vu_check = true;
    else if (a == "--vu-interp") vu_interp = true;
    else if (a == "--stats") print_stats = true;
    else if (a == "--perf" && i + 1 < argc) perf_override = argv[++i];
    else if (a == "--no-realtime") realtime = false;
    else if (a == "--deterministic") deterministic = true;
    else if (iso.empty() && a[0] != '-') iso = a;
    else {
      std::fputs(kUsage, stderr);
      return 2;
    }
  }
  auto apply_overrides = [&] {
    for (const auto& [id, on] : fix_overrides) settings.set_fix(id, on);
    if (!renderer_override.empty()) settings.renderer = renderer_override;
    if (scale_override) settings.scale = scale_override;
    if (draw_distance_override) settings.draw_distance = draw_distance_override;
    if (aa_override >= 0) settings.anti_aliasing = aa_override != 0;
    if (!pc_textures_override.empty()) settings.pc_textures = true, settings.pc_game_dir = pc_textures_override;
    if (!perf_override.empty()) settings.performance_overlay = perf_override;
  };
  if (iso.empty() && !headless && !no_launcher && !want_list_fixes && !want_list_mods) {
    launcher::Model model;
    std::string lerr;
    if (!model.load(settings_path, mods_dir, &lerr)) std::fprintf(stderr, "[launcher] %s\n", lerr.c_str());
    switch (launcher::run(model, &lerr)) {
      case launcher::Result::Play:
        settings = model.settings();
        iso = settings.iso_path;
        break;
      case launcher::Result::Quit: return 0;
      case launcher::Result::Failed:
        std::fprintf(stderr, "[launcher] cannot open the launcher (%s)\n", lerr.c_str());
        break;
    }
  }
  apply_overrides();
  if (want_list_fixes || want_list_mods) {
    if (want_list_fixes) list_fixes(settings);
    if (want_list_mods) list_mods(mods_dir, mods::scan(mods_dir), settings);
    return 0;
  }
  if (iso.empty()) iso = settings.iso_path;
  if (iso.empty()) {
    std::fputs(kUsage, stderr);
    std::fprintf(stderr, "No disc image given, and none set in %s ([game] iso).\n", settings_path.c_str());
    return 2;
  }
  if (!settings.audio) no_audio = true;
  game::PatchOptions patches;
  patches.skip_movies = settings.fix(config::fix_id::kSkipMovies);

  PadScript pad_script;
  {
    std::string perr;
    if (!pad_script.parse(pad_script_text, &perr)) {
      std::fprintf(stderr, "error: --pad-script: %s\n", perr.c_str());
      return 2;
    }
  }

  game::Disc disc;
  std::string err;
  if (!game::load_disc(iso, disc, &err)) {
    std::fprintf(stderr, "error: %s\n", err.c_str());
    return 1;
  }
  const KnownVersion* ver = find_known_version(disc.elf_sha1);
  if (!ver) {
    std::fprintf(stderr, "warning: unknown executable version (sha1 %s): game patches disabled\n", disc.elf_sha1.c_str());
    patches = {};
    patches.skip_movies = false;
  }
  // Community mods: only checked and reported for now; nothing is loaded yet.
  if (!settings.mods.empty()) {
    const mods::Scan found = mods::scan(mods_dir);
    const mods::Plan plan = mods::plan(found, settings.mods, ver ? ver->serial : std::string_view{"unknown"});
    for (const mods::Manifest* m : plan.load)
      std::fprintf(stderr, "[mods] %s %s (not applied yet: there is no mod loader in this build)\n", m->id.c_str(),
                   m->version.c_str());
    for (const mods::Problem& p : plan.problems)
      std::fprintf(stderr, "[mods] left out: %s: %s\n", p.id.c_str(), p.reason.c_str());
  }

  // Emulated memory.
  std::vector<uint8_t> rdram(kRdramSize), scratch(kScratchSize);
  for (const auto& seg : disc.elf.segments) {
    if (seg.type != 1 || seg.memsz == 0) continue;
    if (uint64_t(seg.vaddr) + seg.memsz > kRdramSize || uint64_t(seg.offset) + seg.filesz > disc.elf_bytes.size()) {
      std::fprintf(stderr, "error: ELF segment at 0x%08x does not fit\n", seg.vaddr);
      return 1;
    }
    std::memset(rdram.data() + seg.vaddr, 0, seg.memsz);
    std::memcpy(rdram.data() + seg.vaddr, disc.elf_bytes.data() + seg.offset, seg.filesz);
  }

  auto ctx = std::make_unique<Context>();
  Context& c = *ctx;
  g_ctx = &c;
  std::signal(SIGUSR1, dump_state);
  c.reset();
  c.rdram = rdram.data();
  c.scratch = scratch.data();

  ee::Kernel kernel(c);
  g_kernel = &kernel;
  kernel.trace_syscalls = trace;
  kernel.sif().trace = trace_sif;
  kernel.set_realtime(realtime);
  kernel.set_deterministic(deterministic);
  if (deterministic) iop::set_fixed_clock(1098792000);  // 2004-10-26 12:00 UTC
  if (!frame_dir.empty()) kernel.set_frame_dump(frame_dir, frame_every, frame_from);

  // --hlr: the high-level renderer (experimental) draws the game's world
  // natively, and its image is merged into the PS2 renderer's frame at the
  // point where the game would have drawn the world, one sample per GS
  // sub-sample, so characters, effects, the colour filter and the HUD still
  // come out right on top. F2 switches back to the game's own world.
  // --hlr-view instead shows the high-level renderer's own image (a debug
  // view: world only); F2 switches between it and the PS2 renderer's.
  // The launcher's switch ([video] high_level_renderer) or --hlr decides
  // whether it starts drawing the world. A window on the Vulkan GS always
  // sets it up, so F2 and the developer menu can switch it live; until then
  // it only watches (nothing is skipped or drawn).
  const bool hlr_start = hlr_on || settings.high_level_renderer;
  if (hlr_start || (!headless && settings.renderer == "vulkan")) hlr_on = true;
  const bool hlr_merge = hlr_on && !hlr_view;
  // One Vulkan device for the GS backend and the high-level renderer, so the
  // merged world never leaves the GPU.
  // The window is opened first so the device can present to it too: frames
  // then go from the GS to the screen without leaving the GPU.
  host::Display display;
  gpu::VulkanDevice::Window window_target;
  bool window_made = false;
  std::string window_error;
  if (!headless)
    window_made = display.open_window("ProjectBallas", settings.window_width, settings.window_height, &window_error) &&
                  display.vulkan_target(window_target, &window_error);
  std::shared_ptr<gpu::VulkanDevice> vk_device;
  std::unique_ptr<gs::VulkanBackend> gs_gpu;  // created below
  if (settings.renderer == "vulkan" || hlr_on) {
    std::string verr;
    vk_device = gpu::VulkanDevice::create(&verr, window_made ? &window_target : nullptr);
    if (!vk_device && window_made) {
      std::fprintf(stderr, "[ballas] the renderers' Vulkan device cannot present (%s)\n", verr.c_str());
      vk_device = gpu::VulkanDevice::create(&verr);
    }
    if (!vk_device) std::fprintf(stderr, "[ballas] no Vulkan device (%s)\n", verr.c_str());
  }
  bool hlr_replace = hlr_merge && hlr_start;
  const hlr::Guest guest(c.rdram, kRdramSize);
  // Widescreen (fix widescreen): the game's 16:9 mode, shown at the shape it draws for.
  game::Widescreen widescreen(c);
  widescreen.set_enabled(settings.fix(config::fix_id::kWidescreen));
  // The GS renderer's resolution. In widescreen the frame is stretched to
  // 16:9, so it gets 4/3 as many sub-samples across as down.
  auto gs_options = [&] {
    gs::VulkanBackend::Options o;
    o.scale = unsigned(settings.scale);
    o.aa = settings.anti_aliasing ? 2 : 1;
    o.horizontal = settings.fix(config::fix_id::kWidescreen) ? 4.0f / 3.0f : 1.0f;
    // The screen's height (headless: the window's size in the settings).
    const int screen = window_made ? display.screen_height() : 0;
    o.output_height = unsigned(std::max(screen > 0 ? screen : settings.window_height, 0));
    return o;
  };
  // Draw distance ([video] draw_distance, --draw-distance): the camera's far plane and fog scaled.
  game::DrawDistance draw_distance(c);
  draw_distance.set_scale(float(settings.draw_distance) / 100.0f);
  std::unique_ptr<hlr::FrameCollector> hlr_frames;
  std::unique_ptr<hlr::VulkanRenderer> hlr_renderer;
  // PC textures ([video] pc_textures and pc_game_dir, --pc-textures): the
  // user's PC copy of the game, read in place by the high-level renderer.
  std::unique_ptr<hlr::PcTextureSource> pc_textures;
  hlr::SceneCache hlr_cache;
  std::vector<uint32_t> hlr_image, hlr_depth;
  if (hlr_on) {
    std::string herr;
    hlr::VulkanRenderer::Options ho;
    ho.device = vk_device;
    if (hlr_merge) {
      // A pixel for every sub-sample the GS renderer draws.
      uint32_t sx = 1, sy = 1;
      if (settings.renderer == "vulkan") gs::VulkanBackend::samples(gs_options(), sx, sy);
      ho.width = 640 * sx;
      ho.height = 448 * sy;
      ho.gs_depth = true;
    }
    hlr_renderer = hlr::VulkanRenderer::create(ho, &herr);
    if (hlr_renderer && !hlr_debug.empty()) {
      using View = hlr::VulkanRenderer::DebugView;
      int found = -1;
      for (int k = 0; k < int(View::kCount); ++k)
        if (hlr_debug == hlr::VulkanRenderer::debug_view_info(View(k)).key) found = k;
      if (found < 0) {
        std::fprintf(stderr, "error: --hlr-debug %s: unknown view; one of", hlr_debug.c_str());
        for (int k = 0; k < int(View::kCount); ++k)
          std::fprintf(stderr, " %s", hlr::VulkanRenderer::debug_view_info(View(k)).key);
        std::fprintf(stderr, "\n");
        return 2;
      }
      hlr_renderer->set_debug_view(View(found));
    }
    if (hlr_renderer && hlr_wireframe && !hlr_renderer->set_wireframe(true))
      std::fprintf(stderr, "[hlr] this GPU cannot draw wireframe (no fillModeNonSolid)\n");
    if (hlr_renderer) {
      hlr_frames = std::make_unique<hlr::FrameCollector>(guest);
      hlr_frames->set_replace(hlr_replace);
      if (settings.pc_textures && !settings.pc_game_dir.empty()) {
        pc_textures = std::make_unique<hlr::PcTextureSource>();
        pc_textures->set_synchronous(deterministic);
        std::string perr;
        if (pc_textures->open(settings.pc_game_dir, perr)) {
          std::fprintf(stderr, "[hlr] PC textures: %zu dictionaries in %s\n", pc_textures->dictionaries(),
                       settings.pc_game_dir.c_str());
          hlr_cache.set_texture_source(pc_textures.get());
        } else {
          std::fprintf(stderr, "[hlr] no PC textures: %s\n", perr.c_str());
          pc_textures.reset();
        }
      }
    } else {
      std::fprintf(stderr, "[ballas] no high-level renderer (%s)\n", herr.c_str());
    }
  }
  // Draws the last frame the game finished with the high-level renderer.
  auto hlr_render = [&](int& w, int& h) {
    const hlr::Frame* f = hlr_frames ? hlr_frames->latest() : nullptr;
    return f && hlr_renderer->render(guest, *f, hlr_cache, hlr_image, w, h);
  };

  // Performance overlay (F3): every frame the window shows is timed, with
  // where its time went; CPU, memory and GPU use are sampled twice a second.
  auto perf_frames = std::make_unique<perf::FrameHistory>();
  std::unique_ptr<perf::SystemSampler> perf_system;  // made on this thread: the one that runs the game
  std::unique_ptr<devmenu::PerfOverlay> perf_overlay;
  struct {
    std::chrono::steady_clock::time_point last{};
    bool started = false;
    uint64_t vu1_ns = 0, idle_ns = 0, gs_prims = 0;
    double gs_gpu_ms = 0, gs_wait_ms = 0;
    int width = 0, height = 0;
  } perf_prev;
  // Shows a frame through `present`, timing it.
  auto timed_present = [&](int w, int h, auto&& present) {
    const auto t0 = std::chrono::steady_clock::now();
    const bool ok = present();
    const auto t1 = std::chrono::steady_clock::now();
    const uint64_t vu1_ns = vu::run_ns(1), idle_ns = kernel.idle_sleep_ns(), prims = kernel.gs().stats().prims;
    const double gs_ms = gs_gpu ? gs_gpu->gpu_ms() : -1.0, gs_wait = gs_gpu ? gs_gpu->wait_ms() : -1.0;
    if (perf_prev.started) {
      perf::FrameSample f;
      f.frame_ms = float(std::chrono::duration<double, std::milli>(t0 - perf_prev.last).count());
      f.present_ms = float(std::chrono::duration<double, std::milli>(t1 - t0).count());
      f.vu1_ms = float(double(vu1_ns - perf_prev.vu1_ns) / 1e6);
      f.idle_ms = realtime && !deterministic ? float(double(idle_ns - perf_prev.idle_ns) / 1e6) : -1.0f;
      f.gs_gpu_ms = gs_ms >= 0 ? float(gs_ms - perf_prev.gs_gpu_ms) : -1.0f;
      f.gs_wait_ms = gs_wait >= 0 ? float(gs_wait - perf_prev.gs_wait_ms) : -1.0f;
      f.gs_prims = uint32_t(prims - perf_prev.gs_prims);
      if (hlr_renderer && hlr_replace) {
        const auto& hs = hlr_renderer->stats();
        f.hlr_cpu_ms = float(hs.cpu_ms);
        f.hlr_gpu_ms = float(hs.gpu_wait_ms);
        f.hlr_draws = hs.draws;
        f.hlr_triangles = hs.triangles;
      }
      f.vblank = kernel.stats().vblanks;
      perf_frames->push(f);
    }
    perf_prev.started = true;
    perf_prev.last = t0;
    perf_prev.vu1_ns = vu1_ns, perf_prev.idle_ns = idle_ns, perf_prev.gs_prims = prims;
    perf_prev.gs_gpu_ms = gs_ms, perf_prev.gs_wait_ms = gs_wait;
    perf_prev.width = w, perf_prev.height = h;
    if (perf_system) perf_system->update(0.5);
    return ok;
  };

  // The window shows every second vblank (30 updates per second of game time).
  bool display_open = false;
  bool display_on_device = false;  // presenting from vk_device
  if (!headless) {
    std::string derr = window_error;
    if (window_made && vk_device && vk_device->surface())
      display_on_device = display_open = display.attach(vk_device, &derr);
    if (!display_open && window_made)
      display_open = display.open("ProjectBallas", settings.window_width, settings.window_height, &derr);
    if (display_open) {
      if (settings.fullscreen) display.set_fullscreen(true);
      auto window_keys = [&] {
        if (hlr_frames && display.take_function_key(2)) {
          if (hlr_merge) {
            hlr_replace = !hlr_replace;
            hlr_frames->set_replace(hlr_replace);
            std::fprintf(stderr, "[hlr] world drawn by the %s renderer\n", hlr_replace ? "high-level" : "PS2");
          } else {
            hlr_view = !hlr_view;
            std::fprintf(stderr, "[hlr] showing the %s renderer\n", hlr_view ? "high-level" : "PS2");
          }
        }
        if (display.take_function_key(3) && perf_overlay) perf_overlay->cycle_mode();
        display.set_aspect(widescreen.aspect());
      };
      kernel.set_frame_sink(
          [&, window_keys](const uint32_t* rgba, int w, int h) {
            window_keys();
            int hw = 0, hh = 0;
            if (hlr_view && hlr_render(hw, hh))
              return timed_present(hw, hh, [&] { return display.present(hlr_image.data(), hw, hh); });
            return timed_present(w, h, [&] { return display.present(rgba, w, h); });
          },
          2);
      // The Vulkan GS's frame, straight from the GPU (the high-level
      // renderer's debug view still goes through host memory).
      if (display_on_device)
        kernel.set_device_frame_sink([&, window_keys](uint64_t buffer, int w, int h) {
          if (hlr_view) return -1;
          window_keys();
          return timed_present(w, h, [&] { return display.present_buffer(VkBuffer(buffer), w, h); }) ? 1 : 0;
        });
    } else {
      std::fprintf(stderr, "[ballas] no window (%s): running headless\n", derr.c_str());
    }
  }
  // A headless run still builds every frame the window would show (the GPU
  // renderer's cost depends on it), and drops it; like the window, on the
  // GPU when the GS runs there.
  if (headless)
    kernel.set_device_frame_sink([&](uint64_t, int, int) { return hlr_view ? -1 : 1; });
  if (headless)
    kernel.set_frame_sink(
        [&](const uint32_t*, int, int) {
          int hw = 0, hh = 0;
          if (hlr_view && hlr_frames && hlr_render(hw, hh) && !frame_dir.empty()) {
            // --hlr-view with --dump-frames: the high-level renderer's frames too.
            const uint64_t vb = kernel.stats().vblanks;
            if (vb / 2 % std::max(1, frame_every / 2) == 0) {
              char name[64];
              std::snprintf(name, sizeof name, "/hlr_%06llu.ppm", (unsigned long long)(vb / frame_every));
              if (FILE* f = std::fopen((frame_dir + name).c_str(), "wb")) {
                std::fprintf(f, "P6\n%d %d\n255\n", hw, hh);
                std::vector<uint8_t> row(size_t(hw) * 3);
                for (int y = 0; y < hh; ++y) {
                  for (int x = 0; x < hw; ++x) {
                    const uint32_t px = hlr_image[size_t(y) * hw + x];
                    row[3 * x] = uint8_t(px), row[3 * x + 1] = uint8_t(px >> 8), row[3 * x + 2] = uint8_t(px >> 16);
                  }
                  std::fwrite(row.data(), 1, row.size(), f);
                }
                std::fclose(f);
              }
            }
          }
          return true;
        },
        2);
  // Developer menu (F1 in the window): its lists come from the disc, its
  // actions run as scripts in the game's own script engine.
  game::GameCatalog dev_catalog;
  dev_catalog.load(disc.image);
  game::ScriptBridge dev_bridge(c);
  game::DevTools dev_tools(c, dev_bridge, dev_catalog);
  bool full_colour = settings.fix(config::fix_id::kFullColour);
  bool radiosity = !settings.fix(config::fix_id::kRemoveRadiosityHalo);
  bool radiosity_aligned = settings.fix(config::fix_id::kAlignRadiosity);
  std::unique_ptr<devmenu::DevMenu> dev_menu;
  if (display_open) {
    devmenu::Host host;
    host.bookmarks_path = (std::filesystem::path(settings_path).parent_path() / "teleports.txt").string();
    host.toggles.push_back({"Full colour output", "Show the game's 16-bit output in 24-bit colour (fix full_colour).",
                            [&] { return full_colour; },
                            [&](bool on) { kernel.gs().set_full_colour(full_colour = on); }});
    host.toggles.push_back({"PS2 radiosity glow", "The game's bloom-like radiosity pass (fix remove_radiosity_halo off).",
                            [&] { return radiosity; }, [&](bool on) { kernel.gs().set_radiosity(radiosity = on); }});
    host.toggles.push_back({"Centre the radiosity glow", "Removes the glow's ghost up and left of edges (fix align_radiosity).",
                            [&] { return radiosity_aligned; },
                            [&](bool on) { kernel.gs().set_radiosity_aligned(radiosity_aligned = on); }});
    host.toggles.push_back({"Widescreen", "The game's 16:9 mode with a wider view (fix widescreen).",
                            [&] { return widescreen.enabled(); }, [&](bool on) { widescreen.set_enabled(on); }});
    if (hlr_frames)
      host.toggles.push_back({"High-level renderer draws the world", "Same as F2.", [&] { return hlr_replace; },
                              [&](bool on) { hlr_frames->set_replace(hlr_replace = on); }});
    if (hlr_renderer) {
      using View = hlr::VulkanRenderer::DebugView;
      devmenu::Host::Choice views{"High-level renderer view",
                                  "What the world shows while the high-level renderer draws it (F2 or --hlr).",
                                  {}, {}, [&] { return int(hlr_renderer->debug_view()); },
                                  [&](int k) { hlr_renderer->set_debug_view(View(k)); }};
      for (int k = 0; k < int(View::kCount); ++k) {
        views.options.push_back(hlr::VulkanRenderer::debug_view_info(View(k)).label);
        views.option_help.push_back(hlr::VulkanRenderer::debug_view_info(View(k)).help);
      }
      host.choices.push_back(std::move(views));
      host.toggles.push_back({"Wireframe", "The high-level renderer draws the world's triangles as lines.",
                              [&] { return hlr_renderer->wireframe(); },
                              [&](bool on) { hlr_renderer->set_wireframe(on); }});
    }
    host.stats = [&] {
      const auto& gs = kernel.gs().stats();
      char buf[512];
      std::snprintf(buf, sizeof buf,
                    "vblank %llu   frames shown %llu\nGS: %llu prims, %llu transfers\nVU1: %llu pairs run\n"
                    "menu scripts: %llu started, %llu dropped",
                    (unsigned long long)kernel.stats().vblanks, (unsigned long long)gs.flips,
                    (unsigned long long)gs.prims, (unsigned long long)gs.transfers,
                    (unsigned long long)vu::pairs_run(1), (unsigned long long)dev_bridge.started(),
                    (unsigned long long)dev_bridge.dropped());
      std::string s = buf;
      if (hlr_renderer) {
        const auto& hs = hlr_renderer->stats();
        std::snprintf(buf, sizeof buf, "\nHLR: %u draws, %u triangles, %.1f ms CPU + %.1f ms GPU", hs.draws,
                      hs.triangles, hs.cpu_ms, hs.gpu_wait_ms);
        s += buf;
      }
      return s;
    };
    // The performance overlay: its mode and corner are saved back to the
    // settings file when changed in game (only those two keys).
    perf_system = std::make_unique<perf::SystemSampler>();
    devmenu::PerfOverlay::Info pinfo;
    if (vk_device) {
      pinfo.gpu_name = vk_device->properties().deviceName;
      const auto& mp = vk_device->memory_properties();
      for (uint32_t i = 0; i < mp.memoryHeapCount; ++i)
        if (mp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
          pinfo.vram_total = std::max<uint64_t>(pinfo.vram_total, mp.memoryHeaps[i].size);
    }
    pinfo.renderer = settings.renderer == "vulkan" ? "Vulkan GS " + std::to_string(settings.scale) + "x" : "software GS";
    if (settings.renderer == "vulkan" && settings.anti_aliasing) pinfo.renderer += ", anti-aliasing";
    if (hlr_renderer) pinfo.renderer += ", high-level renderer";
    pinfo.resolution = [&] {
      std::string r = std::to_string(perf_prev.width) + "x" + std::to_string(perf_prev.height) + " frame";
      if (hlr_renderer && hlr_replace)
        r += ", world " + std::to_string(hlr_renderer->width()) + "x" + std::to_string(hlr_renderer->height());
      return r;
    };
    perf_overlay = std::make_unique<devmenu::PerfOverlay>(*perf_frames, *perf_system, std::move(pinfo));
    perf_overlay->set_mode(devmenu::PerfOverlay::mode_from_key(settings.performance_overlay));
    perf_overlay->set_corner(devmenu::PerfOverlay::corner_from_key(settings.performance_corner));
    perf_overlay->on_change([&, path = settings_path] {
      config::Settings saved;
      config::Ini saved_ini;
      std::string e;
      if (!config::load_settings(path, saved, saved_ini, &e)) return;
      saved.performance_overlay = devmenu::PerfOverlay::mode_key(perf_overlay->mode());
      saved.performance_corner = devmenu::PerfOverlay::corner_key(perf_overlay->corner());
      if (!config::save_settings(path, saved, saved_ini, &e))
        std::fprintf(stderr, "[perf] cannot save the overlay settings: %s\n", e.c_str());
    });
    host.performance_tab = [&] { perf_overlay->draw_tab(); };
    display.set_hud([&] { return perf_overlay->visible(); }, [&] { perf_overlay->draw_hud(); });
    dev_menu = std::make_unique<devmenu::DevMenu>(dev_tools, dev_catalog, std::move(host));
    display.set_overlay([&] { dev_menu->draw(); });
  }

  // Controller: the window's keyboard and gamepad, plus any scripted input,
  // copied into the game's pad buffers at every vblank.
  const bool have_window = !headless && display_open;
  // PC control scheme (input/pc_controls.h): keys follow what the player is
  // doing, read from the game (known executable only), and the mouse turns
  // the camera.
  std::unique_ptr<input::PcControls> pc_controls;
  bool camera_turn_hooked = false;
  if (have_window && settings.control_scheme == "pc") {
    if (ver) {
      pc_controls = std::make_unique<input::PcControls>(input::PcControlsOptions{
          settings.mouse_sensitivity / 100.0f, settings.invert_mouse_y});
    } else {
      std::fprintf(stderr, "[ballas] PC controls need a known executable: using the PS2 scheme\n");
    }
  }
  // Sound: the game's voices are mixed on the host and played through SDL
  // when there is a window.
  audio::Mixer mixer(iop::AudioDriver::kVoices);
  host::AudioOut audio_out;
  bool audio_open = false;
  if (have_window && !no_audio) {
    std::string aerr;
    audio_open = audio_out.open(&aerr);
    if (!audio_open) std::fprintf(stderr, "[ballas] no audio output (%s)\n", aerr.c_str());
  }
  // --audio-wav: the mix, paced by guest time, into a WAV file.
  std::unique_ptr<host::WavWriter> wav;
  if (!audio_wav.empty()) {
    wav = std::make_unique<host::WavWriter>();
    if (!wav->open(audio_wav, audio::kOutputRate)) {
      std::fprintf(stderr, "[ballas] cannot write %s\n", audio_wav.c_str());
      wav.reset();
    }
  }
  // --trace-frame: one-frame capture for mapping the renderer (frame_trace.h).
  std::unique_ptr<game::FrameTrace> frame_trace;
  if (!trace_dir.empty()) {
    frame_trace = std::make_unique<game::FrameTrace>(trace_dir, trace_first, trace_count);
    kernel.set_dma_observer([&](int ch, uint32_t chcr, uint32_t madr, uint32_t qwc, uint32_t tadr) {
      frame_trace->dma_start(c, ch, chcr, madr, qwc, tadr);
    });
  }
  bool hlr_hooked = false;
  if (hlr_merge && hlr_frames) {
    // Follow the world point of each frame's DMA packet out of the scratchpad,
    // and merge the world in when the GS gets there.
    kernel.set_spr_copy_observer(
        [&](uint32_t spr, uint32_t madr, uint32_t qwc) { hlr_frames->scratch_copied(spr, madr, qwc); });
    kernel.set_vif1_tag_observer([&](uint32_t tadr) -> uint32_t {
      const hlr::Frame* f = hlr_frames->vif1_tag(tadr);
      if (!f) return hlr_frames->point_after(tadr);
      if (gs_gpu) {
        // Same device: the image stays on the GPU.
        if (!hlr_renderer->render_layer(guest, *f, hlr_cache)) return hlr_frames->point_after(tadr);
        gs::Layer layer;
        layer.width = hlr_renderer->width();
        layer.height = hlr_renderer->height();
        layer.device_buffer = hlr_renderer->layer_buffer();
        kernel.gs().inject(0, layer);
        return hlr_frames->point_after(tadr);
      }
      int w = 0, h = 0;
      if (hlr_renderer->render(guest, *f, hlr_cache, hlr_image, w, h, &hlr_depth))
        kernel.gs().inject(0, gs::Layer{uint32_t(w), uint32_t(h), hlr_image.data(), hlr_depth.data()});
      return hlr_frames->point_after(tadr);
    });
  }
  kernel.set_vblank_hook([&] {
    // The recompiled code registers its functions at boot: hook them after.
    if (hlr_frames && !hlr_hooked) hlr_hooked = hlr_frames->install();
    if (!dev_bridge.installed()) dev_bridge.install();
    widescreen.install();
    draw_distance.install();
    widescreen.tick();
    dev_tools.tick();
    for (auto& [when, command] : dev_commands)
      if (!command.empty() && kernel.stats().vblanks >= when) {
        std::string message;
        const bool ok = dev_tools.execute(command, &message);
        std::fprintf(stderr, "[dev] vblank %llu: %s: %s%s\n", (unsigned long long)kernel.stats().vblanks,
                     command.c_str(), ok ? "" : "failed: ", message.c_str());
        command.clear();
      }
    // --hlr-ab: for comparing the renderers on (nearly) the same scene, the
    // world is drawn by the PS2 renderer for one --dump-every period and by
    // the high-level one for the next, so dumped frames alternate.
    if (hlr_ab && hlr_frames && hlr_merge) {
      const bool on = kernel.stats().vblanks / uint64_t(std::max(1, frame_every)) % 2 == 1;
      if (on != hlr_replace) hlr_frames->set_replace(hlr_replace = on);
    }
    if (frame_trace) frame_trace->vblank(c, kernel.stats().vblanks);
    // --dump-ram: main memory as a raw 32 MB file (ram_<vblank>.bin), for
    // finding game variables by comparing runs with different input.
    if (std::find(ram_dump_at.begin(), ram_dump_at.end(), kernel.stats().vblanks) != ram_dump_at.end()) {
      char name[64];
      std::snprintf(name, sizeof name, "/ram_%06llu.bin", (unsigned long long)kernel.stats().vblanks);
      if (FILE* f = std::fopen((ram_dump_dir + name).c_str(), "wb")) {
        std::fwrite(rdram.data(), 1, rdram.size(), f);
        std::fclose(f);
      }
    }
    PadInput in = pad_script.at(kernel.stats().vblanks);
    if (pc_controls) {
      // Read the mouse every vblank, not only when a frame is shown: at a
      // low frame rate it would otherwise reach the game a frame late, in
      // uneven steps.
      display.pump_events();
      const game::PlayerView view = game::read_player_view(c);
      const input::PcControls::Output out =
          pc_controls->update(display.take_host_input(), view.activity, view.camera_turnable);
      // The turn waits for the game's next frame (game/player_view.h).
      if (!camera_turn_hooked) camera_turn_hooked = game::install_camera_turn_hook();
      in = merge(in, merge(out.pad, display.gamepad_pad()));
      if (view.camera_turnable) {
        if (camera_turn_hooked) game::queue_camera_turn(out.yaw, out.pitch);
        else game::turn_camera(c, out.yaw, out.pitch);
      }
      // A stick (keys or gamepad) turning the camera takes over from the mouse.
      game::set_camera_stick(std::abs(int(in.rx) - 0x80) > 0x20 || std::abs(int(in.ry) - 0x80) > 0x20);
      display.set_mouse_captured(view.activity != input::Activity::Menu);
    } else if (have_window) {
      in = merge(in, display.pad());
    }
    iop::pads().update(c, in);
    if (wav || audio_open) {
      // Sound is mixed as guest time passes: 48000 / 59.94 frames per vblank.
      // When the game runs ahead of the host clock (loading screens skip
      // their idle time), the device only gets what the host clock allows
      // and the rest of the guest time is left out, so loading music keeps
      // its pace instead of being sped up. A WAV file follows guest time.
      static uint64_t written = 0, skipped = 0;
      static auto last_mix = std::chrono::steady_clock::now();
      static double budget = 0;  // frames the host clock allows, plus a little slack
      uint64_t due = kernel.stats().vblanks * uint64_t(audio::kOutputRate) * 1001 / 60000 - skipped;
      if (audio_open && !wav && realtime && !deterministic && due > written) {
        const auto now = std::chrono::steady_clock::now();
        budget = std::min(budget + std::chrono::duration<double>(now - last_mix).count() * audio::kOutputRate,
                          audio::kOutputRate / 5.0);
        last_mix = now;
        const double allowed = std::max(0.0, budget + audio::kOutputRate / 50.0);
        if (double(due - written) > allowed) {
          skipped += due - written - uint64_t(allowed);
          due = written + uint64_t(allowed);
        }
        budget -= double(due - written);
      }
      if (due > written) {
        std::vector<float> buf(size_t(due - written) * 2, 0.0f);
        mixer.mix(buf.data(), int(due - written));
        if (wav) wav->write(buf.data(), int(due - written));
        if (audio_open) audio_out.push(buf.data(), int(due - written));
        written = due;
      }
    }
    // --stats: wall time per 600 vblanks (10 s of game time) and VU counters.
    if (print_stats && kernel.stats().vblanks % 600 == 0) {
      static auto last = std::chrono::steady_clock::now();
      const auto now = std::chrono::steady_clock::now();
      uint64_t runs = 0, bad = 0;
      vu::compiled_check_stats(&runs, &bad);
      static uint64_t last_flips = 0;
      const uint64_t flips = kernel.gs().stats().flips;
      const double secs = std::chrono::duration<double>(now - last).count();
      static uint64_t last_pairs = 0, last_ns = 0;
      const uint64_t pairs = vu::pairs_run(1), ns = vu::run_ns(1);
      std::fprintf(stderr,
                   "[stats] vblank %llu: %.1f s wall, %.1f fps, %.1f M VU1 pairs/s (%.1f ns each, %.0f%% busy), %llu compiled VU entries, %llu checked, "
                   "%llu differ\n",
                   (unsigned long long)kernel.stats().vblanks, secs, secs > 0 ? double(flips - last_flips) / secs : 0.0,
                   secs > 0 ? double(pairs - last_pairs) / secs / 1e6 : 0.0,
                   pairs > last_pairs ? double(ns - last_ns) / double(pairs - last_pairs) : 0.0,
                   secs > 0 ? double(ns - last_ns) / secs / 1e7 : 0.0, (unsigned long long)vu::compiled_entries(),
                   (unsigned long long)runs, (unsigned long long)bad);
      last_pairs = pairs;
      last_ns = ns;
      if (hlr_renderer) {
        const auto& hs = hlr_renderer->stats();
        std::fprintf(stderr,
                     "[stats] hlr: %u draws, %u triangles, %u skipped; %u geometries and %u textures on the GPU; "
                     "last frame %.1f ms CPU + %.1f ms GPU\n",
                     hs.draws, hs.triangles, hs.skipped, hs.geometries, hs.textures, hs.cpu_ms, hs.gpu_wait_ms);
      }
      if (deterministic) {  // to check that runs repeat
        uint64_t h = 0xcbf29ce484222325ull;
        for (size_t i = 0; i < rdram.size(); i += 8) {
          uint64_t v;
          std::memcpy(&v, rdram.data() + i, 8);
          h = (h ^ v) * 0x100000001b3ull;
        }
        std::fprintf(stderr, "[stats] ram hash %016llx\n", (unsigned long long)h);
      }
      last = now;
      last_flips = flips;
    }
  });
  // GS renderer: compute shaders on the GPU, or the software reference.
  if (settings.renderer == "vulkan") {
    std::string gerr;
    gs::VulkanBackend::Options gopts = gs_options();
    gopts.device = vk_device;
    gs_gpu = gs::VulkanBackend::create(gopts, &gerr);
    if (gs_gpu) kernel.gs().set_backend(gs_gpu.get());
    else std::fprintf(stderr, "[ballas] GPU renderer unavailable (%s): using the software renderer\n", gerr.c_str());
  }
  kernel.gs().set_full_colour(settings.fix(config::fix_id::kFullColour));
  kernel.gs().set_radiosity(!settings.fix(config::fix_id::kRemoveRadiosityHalo));
  kernel.gs().set_radiosity_aligned(settings.fix(config::fix_id::kAlignRadiosity));

  if (!memcard_set && !deterministic) memcard_dir = config::default_memcard_dir();
  if (!memcard_dir.empty()) std::fprintf(stderr, "[ballas] memory card in slot 1: %s\n", memcard_dir.c_str());
  iop::install_hle_servers(kernel.sif(), disc.image, [&kernel] { return kernel.guest_ms(); },
                           audio_open || wav ? &mixer : nullptr, memcard_dir);
  game::install_patches(patches);
  c.hooks = &kernel;

#ifdef BALLAS_HAVE_GENERATED
  ballas_recomp_register();
  std::fprintf(stderr, "[ballas] using recompiled code\n");
#else
  std::fprintf(stderr, "[ballas] no recompiled code in this build: running the interpreter\n");
#endif

  // VU microprograms compiled ahead of time, from regions captured earlier
  // with --vu-capture (see README).
#ifdef BALLAS_HAVE_VU1
  ballas_vu1_register();
#endif
  if (vu_interp) vu::set_compiled_mode(vu::CompiledMode::Off);
  else if (vu_check) vu::set_compiled_mode(vu::CompiledMode::Check);
  if (!vu_capture.empty()) {
    std::filesystem::create_directories(vu_capture);
    vu::set_capture_dir(vu_capture);
  }
  if (vu::compiled_count())
    std::fprintf(stderr, "[ballas] %zu compiled VU microprograms%s\n", vu::compiled_count(),
                 vu_interp ? " (disabled)" : vu_check ? " (checked against the interpreter)" : "");

  std::fprintf(stderr, "[ballas] booting %s (entry 0x%08x)\n", disc.boot_path.c_str(), disc.elf.entry);
  const int code = kernel.run(disc.elf.entry, "cdrom0:\\" + disc.boot_path + ";1");
  const auto& s = kernel.stats();
  const auto& d = rt::stats();
  std::fprintf(stderr, "[ballas] exit %d: %llu syscalls, %llu thread switches, %llu vblanks; calls %llu direct, %llu interpreted\n",
               code, (unsigned long long)s.syscalls, (unsigned long long)s.switches, (unsigned long long)s.vblanks,
               (unsigned long long)d.direct, (unsigned long long)d.interpreted);
  if (vu_check) {
    uint64_t runs = 0, bad = 0;
    vu::compiled_check_stats(&runs, &bad);
    std::fprintf(stderr, "[ballas] VU check: %llu runs, %llu differ\n", (unsigned long long)runs,
                 (unsigned long long)bad);
  }
  return code;
}
