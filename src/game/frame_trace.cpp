// SPDX-License-Identifier: GPL-3.0-or-later
#include "game/frame_trace.h"

#include <cstdarg>
#include <cstdio>
#include <filesystem>
#include <vector>

#include "runtime/dispatch.h"
#include "runtime/memory.h"

namespace ballas::game {

namespace {

// One function entry. Written as is to calls.bin (little-endian, 28 bytes).
struct CallRecord {
  uint32_t addr, ra, sp, a0, a1, a2, a3;
};
static_assert(sizeof(CallRecord) == 28);

std::vector<CallRecord> g_calls;
std::string g_dma;  // dma.txt, built as transfers start

bool trace_hook(Context& c, uint32_t addr) {
  g_calls.push_back({addr, c.gpr[31].uw[0], c.gpr[29].uw[0], c.gpr[4].uw[0], c.gpr[5].uw[0], c.gpr[6].uw[0],
                     c.gpr[7].uw[0]});
  return false;
}

uint32_t dma_addr(uint32_t a) { return (a & 0x80000000u) ? 0x70000000u | (a & 0x3FF0u) : a & 0x01FFFFF0u; }

__attribute__((format(printf, 2, 3))) void appendf(std::string& s, const char* fmt, ...) {
  char buf[256];
  va_list ap;
  va_start(ap, fmt);
  std::vsnprintf(buf, sizeof buf, fmt, ap);
  va_end(ap);
  s += buf;
}

bool write_file(const std::string& path, const void* data, size_t size) {
  FILE* f = std::fopen(path.c_str(), "wb");
  if (!f) return false;
  const bool ok = std::fwrite(data, 1, size, f) == size;
  return std::fclose(f) == 0 && ok;
}

}  // namespace

FrameTrace::FrameTrace(std::string dir, uint64_t first, uint64_t count)
    : dir_(std::move(dir)), first_(first), count_(count ? count : 1) {}

void FrameTrace::start() {
  g_calls.clear();
  g_calls.reserve(1 << 22);
  g_dma.clear();
  rt::set_all_entry_hooks(trace_hook);
  active_ = true;
}

void FrameTrace::finish(Context& c) {
  rt::set_all_entry_hooks(nullptr);
  active_ = false;
  done_ = true;
  std::error_code ec;
  std::filesystem::create_directories(dir_, ec);
  const bool ok = write_file(dir_ + "/calls.bin", g_calls.data(), g_calls.size() * sizeof(CallRecord)) &&
                  write_file(dir_ + "/dma.txt", g_dma.data(), g_dma.size()) &&
                  write_file(dir_ + "/ram.bin", c.rdram, kRdramSize) &&
                  write_file(dir_ + "/spr.bin", c.scratch, kScratchSize);
  std::fprintf(stderr, "[trace] %s: %zu calls, %zu bytes of DMA log\n", ok ? "wrote" : "FAILED to write",
               g_calls.size(), g_dma.size());
  g_calls = {};
  g_dma = {};
}

void FrameTrace::vblank(Context& c, uint64_t vblank) {
  if (done_) return;
  if (!active_ && vblank >= first_) {
    std::fprintf(stderr, "[trace] capturing vblanks %llu-%llu into %s\n", (unsigned long long)first_,
                 (unsigned long long)(first_ + count_ - 1), dir_.c_str());
    start();
  } else if (active_ && vblank >= first_ + count_) {
    finish(c);
  }
}

void FrameTrace::dma_start(Context& c, int ch, uint32_t chcr, uint32_t madr, uint32_t qwc, uint32_t tadr) {
  if (!active_ || (ch != 1 && ch != 2)) return;
  // The transfer is logged against the call it starts in (the last entry).
  appendf(g_dma, "kick ch %d call %zu chcr %08x madr %08x qwc %u tadr %08x\n", ch, g_calls.size(), chcr, madr,
          qwc, tadr);
  if (((chcr >> 2) & 3) != 1) {  // normal mode: one block
    appendf(g_dma, "  data %08x qwc %u\n", madr, qwc);
    return;
  }
  // Source chain. A first block when QWC is non-zero, then the tags.
  if (qwc) appendf(g_dma, "  data %08x qwc %u\n", madr, qwc);
  uint32_t t = tadr, stack[2] = {}, sp = 0;
  for (int n = 0; n < 200000; ++n) {
    const uint32_t lo = mem::read<uint32_t>(c, dma_addr(t)), hi = mem::read<uint32_t>(c, dma_addr(t) + 4);
    const uint32_t q = lo & 0xFFFF, id = (lo >> 28) & 7, a = hi;
    const uint32_t after = t + 16 + q * 16;  // just past the data that follows the tag
    static const char* const kNames[] = {"refe", "cnt", "next", "ref", "refs", "call", "ret", "end"};
    const bool inline_data = id == 1 || id == 2 || id == 5 || id == 6 || id == 7;
    appendf(g_dma, "  tag %08x %-4s qwc %u data %08x\n", t, kNames[id], q, inline_data ? t + 16 : a);
    switch (id) {
      case 0: return;                                    // refe
      case 1: t = after; break;                          // cnt
      case 2: t = a; break;                              // next
      case 3: case 4: t += 16; break;                    // ref, refs
      case 5: if (sp < 2) stack[sp++] = after; t = a; break;  // call
      case 6: if (sp == 0) return; t = stack[--sp]; break;    // ret
      default: return;                                   // end
    }
  }
  appendf(g_dma, "  (chain cut at 200000 tags)\n");
}

}  // namespace ballas::game
