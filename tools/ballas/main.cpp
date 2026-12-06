// SPDX-License-Identifier: GPL-3.0-or-later
//
// ballas: runs the game from the user's own disc image.
//
//   ballas <game.iso> [--trace-syscalls] [--trace-sif]
//
// Phase 2 (minimal runtime): the main executable is loaded into emulated
// RDRAM and started under the HLE kernel. Code runs through the recompiled
// functions when the build includes them, otherwise through the interpreter.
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
#include "ee/kernel.h"
#include "gs/vulkan/gs_vulkan.h"
#include "host/audio_out.h"
#include "host/display.h"
#include "iop/audio_driver.h"
#include "game/disc.h"
#include "game/patches.h"
#include "iop/hle_servers.h"
#include "iop/pad.h"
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
    "usage: ballas <game.iso> [--trace-syscalls] [--trace-sif] [--play-movies] [--headless] [--no-audio] [--audio-wav <file>]\n"
    "              [--gs vulkan|software] [--ps2-colour] [--ps2-radiosity] [--dump-frames <dir> [--dump-every <vblanks>]]\n"
    "              [--pad-script <first>-<last>:<inputs>,...]\n"
    "              [--vu-capture <dir>] [--vu-check] [--vu-interp] [--stats] [--no-realtime] [--deterministic]\n";

int main(int argc, char** argv) {
  std::string iso;
  bool trace = false, trace_sif = false;
  std::string frame_dir;
  int frame_every = 30;
  std::string pad_script_text;
  std::string vu_capture;
  bool vu_check = false, vu_interp = false, print_stats = false, realtime = true, deterministic = false;
  bool headless = false;
  bool no_audio = false;
  bool ps2_colour = false;
  bool ps2_radiosity = false;
  std::string audio_wav;
  std::string gs_renderer = "vulkan";
  game::PatchOptions patches;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--trace-syscalls") trace = true;
    else if (a == "--trace-sif") trace_sif = true;
    else if (a == "--play-movies") patches.skip_movies = false;
    else if (a == "--headless") headless = true;
    else if (a == "--no-audio") no_audio = true;
    else if (a == "--ps2-colour") ps2_colour = true;
    else if (a == "--ps2-radiosity") ps2_radiosity = true;
    else if (a == "--audio-wav" && i + 1 < argc) audio_wav = argv[++i];
    else if (a == "--gs" && i + 1 < argc) gs_renderer = argv[++i];
    else if (a == "--dump-frames" && i + 1 < argc) frame_dir = argv[++i];
    else if (a == "--dump-every" && i + 1 < argc) frame_every = std::atoi(argv[++i]);
    else if (a == "--pad-script" && i + 1 < argc) pad_script_text = argv[++i];
    else if (a == "--vu-capture" && i + 1 < argc) vu_capture = argv[++i];
    else if (a == "--vu-check") vu_check = true;
    else if (a == "--vu-interp") vu_interp = true;
    else if (a == "--stats") print_stats = true;
    else if (a == "--no-realtime") realtime = false;
    else if (a == "--deterministic") deterministic = true;
    else if (iso.empty() && a[0] != '-') iso = a;
    else {
      std::fputs(kUsage, stderr);
      return 2;
    }
  }
  if (iso.empty()) {
    std::fputs(kUsage, stderr);
    return 2;
  }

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
  if (!frame_dir.empty()) kernel.set_frame_dump(frame_dir, frame_every);

  // The window shows every second vblank (30 updates per second of game time).
  host::Display display;
  bool display_open = false;
  if (!headless) {
    std::string derr;
    display_open = display.open("ProjectBallas", 1280, 960, &derr);
    if (display_open) {
      kernel.set_frame_sink([&display](const uint32_t* rgba, int w, int h) { return display.present(rgba, w, h); }, 2);
    } else {
      std::fprintf(stderr, "[ballas] no window (%s): running headless\n", derr.c_str());
    }
  }
  // Controller: the window's keyboard and gamepad, plus any scripted input,
  // copied into the game's pad buffers at every vblank.
  const bool have_window = !headless && display_open;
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
  kernel.set_vblank_hook([&] {
    PadInput in = pad_script.at(kernel.stats().vblanks);
    if (have_window) in = merge(in, display.pad());
    iop::pads().update(c, in);
    if (wav || audio_open) {
      // Sound is mixed as guest time passes: 48000 / 59.94 frames per vblank.
      static uint64_t written = 0;
      const uint64_t due = kernel.stats().vblanks * uint64_t(audio::kOutputRate) * 1001 / 60000;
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
  std::unique_ptr<gs::VulkanBackend> gs_gpu;
  if (gs_renderer == "vulkan") {
    std::string gerr;
    gs_gpu = gs::VulkanBackend::create(&gerr);
    if (gs_gpu) kernel.gs().set_backend(gs_gpu.get());
    else std::fprintf(stderr, "[ballas] GPU renderer unavailable (%s): using the software renderer\n", gerr.c_str());
  }
  kernel.gs().set_full_colour(!ps2_colour);
  kernel.gs().set_radiosity(ps2_radiosity);

  iop::install_hle_servers(kernel.sif(), disc.image, [&kernel] { return kernel.guest_ms(); },
                           audio_open || wav ? &mixer : nullptr);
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
