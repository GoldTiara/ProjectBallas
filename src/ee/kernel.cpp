// SPDX-License-Identifier: GPL-3.0-or-later
#include "ee/kernel.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <thread>

#include "r5900/semantics.h"
#include "runtime/dispatch.h"
#include "runtime/memory.h"
#include "vu/vu_micro.h"

namespace ballas::ee {

namespace {

// Register numbers.
enum : uint32_t { V0 = 2, V1 = 3, A0 = 4, A1 = 5, A2 = 6, A3 = 7, T0 = 8, GP = 28, SP = 29, RA = 31 };

constexpr uint64_t kHsyncPerSecond = 15734;  // NTSC
constexpr uint64_t kHsyncPerFrame = 262;     // one field
constexpr uint64_t kBusClock = 147456000;    // EE bus clock, Hz
constexpr uint64_t kCyclesPerHsync = kBusClock / kHsyncPerSecond;
// Deterministic clock: guest time per poll (8192 backward branches, about
// 80k EE instructions) and per system call.
constexpr uint64_t kDeterministicPollCycles = 40000;
constexpr uint64_t kDeterministicSyscallCycles = 200;
constexpr uint32_t kMemSize = 32u << 20;
constexpr uint32_t kInterruptStackTop = 0x000A0000;  // kernel area, unused by games
// COP0 Status for user threads: CU0-2, EDI, EIE, IM2/IM3, user mode, IE.
// libkernel reads it to tell thread context (IE set) from handler context.
constexpr uint32_t kThreadStatus = 0x70030C11;
// Handlers run with interrupts masked (IE and EIE clear).
constexpr uint32_t kHandlerStatus = kThreadStatus & ~0x10001u;
constexpr uint32_t kThreadContextSize = 0x2A0;       // reserved at the top of each stack
constexpr uint32_t kSyscallTable = 0x80000400;       // user-installed syscall handlers
constexpr uint32_t kSyscallTableEntries = 0x100;

// INTC causes.
constexpr int kIntcGs = 0;
constexpr int kIntcVblankStart = 2;
constexpr int kIntcVblankEnd = 3;
constexpr int kIntcTimer0 = 9;  // TIM0-TIM3 are causes 9-12

// Timer MODE bits.
constexpr uint32_t kTmZret = 1u << 6, kTmCue = 1u << 7, kTmCmpe = 1u << 8, kTmOvfe = 1u << 9;
constexpr uint32_t kTmEquf = 1u << 10, kTmOvff = 1u << 11;

uint64_t timer_divider(uint32_t mode) {
  switch (mode & 3) {
    case 0: return 1;
    case 1: return 16;
    case 2: return 256;
    default: return kCyclesPerHsync;  // H-BLANK
  }
}

int64_t floor_div(int64_t a, int64_t b) { return a >= 0 ? a / b : -((-a + b - 1) / b); }

// Number of t in (from, to] with t = r (mod m).
int64_t hits(int64_t from, int64_t to, int64_t m, int64_t r) {
  return floor_div(to - r, m) - floor_div(from - r, m);
}

// Error codes returned by the kernel (negative KE_* values).
constexpr int64_t kError = -1;

const char* syscall_name(int n) {
  switch (n) {
    case 0x01: return "ResetEE";
    case 0x02: return "SetGsCrt";
    case 0x04: return "Exit";
    case 0x10: return "AddIntcHandler";
    case 0x11: return "RemoveIntcHandler";
    case 0x12: return "AddDmacHandler";
    case 0x13: return "RemoveDmacHandler";
    case 0x14: return "_EnableIntc";
    case 0x15: return "_DisableIntc";
    case 0x16: return "_EnableDmac";
    case 0x17: return "_DisableDmac";
    case 0x20: return "CreateThread";
    case 0x21: return "DeleteThread";
    case 0x22: return "StartThread";
    case 0x23: return "ExitThread";
    case 0x24: return "ExitDeleteThread";
    case 0x25: return "TerminateThread";
    case 0x29: return "ChangeThreadPriority";
    case 0x2b: return "RotateThreadReadyQueue";
    case 0x2f: return "GetThreadId";
    case 0x30: return "ReferThreadStatus";
    case 0x32: return "SleepThread";
    case 0x33: return "WakeupThread";
    case 0x37: return "SuspendThread";
    case 0x39: return "ResumeThread";
    case 0x3c: return "SetupThread";
    case 0x3d: return "SetupHeap";
    case 0x3e: return "EndOfHeap";
    case 0x40: return "CreateSema";
    case 0x41: return "DeleteSema";
    case 0x42: return "SignalSema";
    case 0x44: return "WaitSema";
    case 0x45: return "PollSema";
    case 0x47: return "ReferSemaStatus";
    case 0x4b: return "GetOsdConfigParam";
    case 0x5c: return "EnableIntcHandler";
    case 0x5d: return "DisableIntcHandler";
    case 0x5e: return "EnableDmacHandler";
    case 0x5f: return "DisableDmacHandler";
    case 0x64: return "FlushCache";
    case 0x70: return "GsGetIMR";
    case 0x71: return "GsPutIMR";
    case 0x73: return "SetVSyncFlag";
    case 0x74: return "SetSyscall";
    case 0x75: return "_print";
    case 0x76: return "SifDmaStat";
    case 0x77: return "SifSetDma";
    case 0x78: return "SifSetDChain";
    case 0x79: return "SifSetReg";
    case 0x7a: return "SifGetReg";
    case 0x7c: return "Deci2Call";
    case 0x7e: return "MachineType";
    case 0x7f: return "GetMemorySize";
    case 0xfc: return "SetAlarm";
    case 0xfe: return "ReleaseAlarm";
    default: return nullptr;
  }
}

}  // namespace

Kernel::Kernel(Context& c) : c_(c), sif_(c) {}
Kernel::~Kernel() = default;

// ---------------------------------------------------------------------------
// Boot
// ---------------------------------------------------------------------------

int Kernel::run(uint32_t entry, const std::string& boot_path) {
  start_time_ = std::chrono::steady_clock::now();
  vblank_wall_ = start_time_;
  next_vblank_ = kHsyncPerFrame;
  home_ = host::Fiber::from_current_thread();

  // The main thread starts at the ELF entry with an empty register file. crt0
  // sets up its own stack and gp through SetupThread.
  auto t = std::make_unique<Thread>();
  t->id = next_thread_id_++;
  t->entry = entry;
  t->priority = t->init_priority = 0;
  t->state = ThreadState::Ready;
  t->ready_seq = ready_seq_++;
  std::memset(&t->regs, 0, sizeof t->regs);
  t->regs.status = kThreadStatus;
  const int id = t->id;
  threads_[id] = std::move(t);
  boot_path_ = boot_path;

  Thread& main = *threads_[id];
  main.fiber = host::Fiber::create([this, id] { thread_main(id); });
  current_ = id;
  load_regs(main.regs);
  host::Fiber::switch_to(*home_, *main.fiber);
  return exit_code_;
}

void Kernel::thread_main(int id) {
  Thread& t = *threads_.at(id);
  rt::call(c_, t.entry);
  // Returning from the thread function is ExitThread().
  exit_thread();
}

// ---------------------------------------------------------------------------
// Scheduling
// ---------------------------------------------------------------------------

void Kernel::save_regs(ThreadRegs& r) {
  std::memcpy(r.gpr, c_.gpr, sizeof r.gpr);
  r.hi = c_.hi;
  r.lo = c_.lo;
  r.sa = c_.sa;
  std::memcpy(r.fpr, c_.fpr, sizeof r.fpr);
  r.facc = c_.facc;
  r.fcr31 = c_.fcr31;
  r.status = c_.cop0[12];
}

void Kernel::load_regs(const ThreadRegs& r) {
  std::memcpy(c_.gpr, r.gpr, sizeof r.gpr);
  c_.hi = r.hi;
  c_.lo = r.lo;
  c_.sa = r.sa;
  std::memcpy(c_.fpr, r.fpr, sizeof r.fpr);
  c_.facc = r.facc;
  c_.fcr31 = r.fcr31;
  c_.cop0[12] = r.status;
}

void Kernel::make_ready(Thread& t) {
  t.state = ThreadState::Ready;
  t.wait = WaitKind::None;
  t.ready_seq = ready_seq_++;
  need_resched_ = true;
}

Thread* Kernel::pick_next() {
  Thread* best = nullptr;
  for (auto& [id, t] : threads_) {
    if (t->state != ThreadState::Ready || t->spins) continue;
    if (!best || t->priority < best->priority ||
        (t->priority == best->priority && t->ready_seq < best->ready_seq))
      best = t.get();
  }
  // The running thread keeps the CPU against equal-priority threads.
  Thread* cur = threads_.count(current_) ? threads_.at(current_).get() : nullptr;
  if (cur && cur->state == ThreadState::Ready && best && best->priority == cur->priority) return cur;
  return best;
}

void Kernel::switch_to(Thread& next) {
  if (next.id == current_) return;
  ++stats_.switches;
  Thread& prev = *threads_.at(current_);
  save_regs(prev.regs);
  current_ = next.id;
  load_regs(next.regs);
  host::Fiber::switch_to(*prev.fiber, *next.fiber);
  // Resumed: whoever switched back to us already loaded our registers.
}

void Kernel::reschedule() {
  need_resched_ = false;
  if (in_interrupt_) return;
  for (;;) {
    if (exited_) {
      Thread& cur = *threads_.at(current_);
      host::Fiber::switch_to(*cur.fiber, *home_);
    }
    Thread* next = pick_next();
    if (next) {
      switch_to(*next);
      return;
    }
    // Every thread is waiting: let time pass until an interrupt wakes one.
    // The idle loop runs with interrupts enabled whatever the last thread had.
    const uint32_t status = c_.cop0[12];
    c_.cop0[12] = kThreadStatus;
    poll_events(true);
    c_.cop0[12] = status;
  }
}

void Kernel::block_current(WaitKind kind, int id) {
  Thread& t = *current();
  t.state = ThreadState::Waiting;
  t.wait = kind;
  t.wait_id = id;
  reschedule();
}

// ---------------------------------------------------------------------------
// Time and interrupts
// ---------------------------------------------------------------------------

void Kernel::dump_threads() const {
  static const char* kState[] = {"dormant", "ready", "waiting", "suspended", "wait-suspended"};
  static const char* kWait[] = {"", " sleep", " sema"};
  for (const auto& [id, t] : threads_) {
    std::fprintf(stderr, "[kernel] thread %d%s prio %d %s%s", id, id == current_ ? "*" : "", t->priority,
                 kState[int(t->state)], kWait[int(t->wait)]);
    if (t->wait == WaitKind::Sema) std::fprintf(stderr, " %d", t->wait_id);
    std::fprintf(stderr, " pc=%08x ra=%08x\n", id == current_ ? c_.pc : t->regs.gpr[31].uw[0] /* saved */,
                 id == current_ ? c_.gpr[31].uw[0] : t->regs.gpr[31].uw[0]);
    // Likely return addresses on the stack (words that point into code
    // right after a jal), as a rough backtrace.
    const uint32_t sp = id == current_ ? c_.gpr[SP].uw[0] : t->regs.gpr[SP].uw[0];
    std::fprintf(stderr, "[kernel]   stack:");
    int shown = 0;
    for (uint32_t a = sp; a < sp + 0x800 && shown < 12; a += 4) {
      if (!mem::host_ptr(c_, a)) break;
      const uint32_t v = mem::read<uint32_t>(c_, a);
      if (v < 0x00100008 || v >= 0x008A6000 || (v & 3)) continue;
      const uint32_t call = mem::read<uint32_t>(c_, v - 8);
      if ((call >> 26) != 3 && (call & 0xFC00003F) != 9) continue;  // jal / jalr
      std::fprintf(stderr, " %08x", v);
      ++shown;
    }
    std::fprintf(stderr, "\n");
  }
  for (const auto& [id, s] : semas_)
    std::fprintf(stderr, "[kernel] sema %d count %d/%d waiters %zu\n", id, s.count, s.max_count, s.waiters.size());
}

uint64_t Kernel::now_hsync() const {
  if (deterministic_) return virt_cycles_ / kCyclesPerHsync + idle_hsync_;
  const auto dt = std::chrono::steady_clock::now() - start_time_ - gs_time_;
  const uint64_t us = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(dt).count());
  return us * kHsyncPerSecond / 1000000 + idle_hsync_;
}

// The clock the game's timers read. The game measures each frame with
// them (CTimer's time step) right after it waits for the vblank. Host time
// alone made that measure jitter by a few milliseconds (when the host gets
// to the vblank, and back to the game, varies), so time steps went from 1.4
// to 2.0 instead of a steady 1.67 at 30 fps and everything moved in uneven
// steps. So the clock is the time of the last vblank, at which the game
// wakes, plus the host time since the host raised it (at most a frame).
uint64_t Kernel::now_cycles() const {
  if (in_interrupt_) return handler_cycles_;
  if (deterministic_) return virt_cycles_ + idle_hsync_ * kCyclesPerHsync;
  const auto dt = std::chrono::steady_clock::now() - vblank_wall_;
  const uint64_t us = uint64_t(std::max<int64_t>(0, std::chrono::duration_cast<std::chrono::microseconds>(dt).count()));
  return vblank_cycles_ + std::min(us * (kBusClock / 1000000), kHsyncPerFrame * kCyclesPerHsync - 1);
}

// ---------------------------------------------------------------------------
// EE timers
// ---------------------------------------------------------------------------

int64_t Kernel::timer_ticks(const EeTimer& t, uint64_t now) const {
  if (!(t.mode & kTmCue) || now < t.base_cycle) return t.base_count;
  return t.base_count + int64_t((now - t.base_cycle) / timer_divider(t.mode));
}

uint32_t Kernel::timer_count(const EeTimer& t, uint64_t now) const {
  const int64_t ticks = timer_ticks(t, now);
  if ((t.mode & kTmZret) && t.comp) return uint32_t(ticks % int64_t(t.comp));
  return uint32_t(ticks & 0xFFFF);
}

void Kernel::timer_rebase(EeTimer& t, uint64_t now, uint32_t count) {
  t.base_cycle = now;
  t.base_count = count;
  t.checked = count;
}

void Kernel::update_timer(EeTimer& t, uint64_t now) {
  if (!(t.mode & kTmCue)) return;
  const int64_t ticks = timer_ticks(t, now);
  if (ticks <= t.checked) return;
  if ((t.mode & kTmZret) && t.comp) {
    if (hits(t.checked, ticks, t.comp, 0) > 0) {
      t.mode |= kTmEquf;
      t.pending |= (t.mode & kTmCmpe) != 0;
    }
  } else {
    if (hits(t.checked, ticks, 0x10000, t.comp & 0xFFFF) > 0) {
      t.mode |= kTmEquf;
      t.pending |= (t.mode & kTmCmpe) != 0;
    }
    if (hits(t.checked, ticks, 0x10000, 0) > 0) {
      t.mode |= kTmOvff;
      t.pending |= (t.mode & kTmOvfe) != 0;
    }
  }
  t.checked = ticks;
}

void Kernel::poll_timers(uint64_t now) {
  for (int i = 0; i < 4; ++i) {
    EeTimer& t = timers_[i];
    update_timer(t, now);
    if (t.pending && !in_interrupt_) {
      t.pending = false;
      raise_intc(kIntcTimer0 + i);
    }
  }
}

uint64_t Kernel::next_timer_event(uint64_t now) const {
  uint64_t best = UINT64_MAX;
  for (const EeTimer& t : timers_) {
    if (!(t.mode & kTmCue) || !(t.mode & (kTmCmpe | kTmOvfe))) continue;
    const int64_t cur = std::max(timer_ticks(t, now), t.checked);
    int64_t next = INT64_MAX;
    auto next_hit = [&](int64_t m, int64_t r) { return cur + 1 + ((r - (cur + 1)) % m + m) % m; };
    if ((t.mode & kTmZret) && t.comp) {
      if (t.mode & kTmCmpe) next = next_hit(t.comp, 0);
    } else {
      if (t.mode & kTmCmpe) next = std::min(next, next_hit(0x10000, t.comp & 0xFFFF));
      if (t.mode & kTmOvfe) next = std::min(next, next_hit(0x10000, 0));
    }
    if (next == INT64_MAX) continue;
    best = std::min(best, t.base_cycle + uint64_t(next - t.base_count) * timer_divider(t.mode));
  }
  return best;
}

uint64_t Kernel::timer_read(uint32_t reg) {
  EeTimer& t = timers_[(reg >> 11) & 3];
  const uint64_t now = now_cycles();
  update_timer(t, now);
  switch (reg & 0x7F0) {
    case 0x00: return timer_count(t, now);
    case 0x10: return t.mode;
    case 0x20: return t.comp;
    case 0x30: return t.hold;
    default: return 0;
  }
}

void Kernel::timer_write(uint32_t reg, uint32_t value) {
  EeTimer& t = timers_[(reg >> 11) & 3];
  const uint64_t now = now_cycles();
  update_timer(t, now);  // events up to now are kept before any rebase
  switch (reg & 0x7F0) {
    case 0x00: timer_rebase(t, now, value & 0xFFFF); break;
    case 0x10: {
      const uint32_t count = timer_count(t, now);
      const uint32_t flags = (t.mode & (kTmEquf | kTmOvff)) & ~(value & (kTmEquf | kTmOvff));
      t.mode = (value & 0x3FF) | flags;
      timer_rebase(t, now, count);
      break;
    }
    case 0x20: t.comp = value & 0xFFFF; break;
    case 0x30: t.hold = value & 0xFFFF; break;
  }
}

void Kernel::poll_events(bool idle) {
  if (in_interrupt_) return;
  uint64_t now = now_hsync();
  if (idle) {
    // Nothing can run: jump straight to the next event.
    uint64_t next = next_vblank_;
    for (const auto& [id, a] : alarms_) next = std::min(next, a.due_hsync);
    const uint64_t timer = next_timer_event(now_cycles());
    if (timer != UINT64_MAX) next = std::min(next, (timer + kCyclesPerHsync - 1) / kCyclesPerHsync);
    if (next > now) {
      // Real-time runs wait for it, so the game keeps the pace of the host
      // clock (and of the sound it plays), but only while it draws in 3D:
      // loading screens are 2D only, and there idle time is skipped, so
      // loading is not held to the PS2's disc speed.
      const bool drawing = stats_.vblanks <= last_drawn_vblank_ + 2;
      if (realtime_ && !deterministic_ && drawing) {
        // Short sleeps: an interrupt can come sooner than the next
        // scheduled event.
        const uint64_t us = std::min<uint64_t>((next - now) * 1000000 / kHsyncPerSecond, 2000);
        std::this_thread::sleep_for(std::chrono::microseconds(us));
        now = now_hsync();
      } else {
        idle_hsync_ += next - now;
        now = next;
      }
    }
  }
  while (now >= next_vblank_) {
    if (!deterministic_) {
      vblank_cycles_ = std::max(vblank_cycles_, next_vblank_ * kCyclesPerHsync);
      vblank_wall_ = std::chrono::steady_clock::now();
    }
    next_vblank_ += kHsyncPerFrame;
    ++stats_.vblanks;
    // Loading screens run a few hundred VU1 pairs a frame; a 3D frame runs
    // hundreds of thousands.
    const uint64_t vu1 = vu::pairs_run(1);
    if (vu1 - vu1_at_vblank_ > 20000) last_drawn_vblank_ = stats_.vblanks;
    vu1_at_vblank_ = vu1;
    gs_csr_ = (gs_csr_ ^ 0x2000) | 0x8;  // FIELD toggles, VSINT is raised
    if (vsync_flag_ptr_) {
      mem::write<uint32_t>(c_, vsync_flag_ptr_, 1);
      if (vsync_csr_ptr_) mem::write<uint64_t>(c_, vsync_csr_ptr_, gs_csr_);
    }
    if (vblank_hook_) vblank_hook_();
    raise_intc(kIntcVblankStart);
    raise_intc(kIntcVblankEnd);
    GsClock gs_clock(*this);
    if (frame_every_ > 0 && stats_.vblanks >= frame_from_ && stats_.vblanks % uint64_t(frame_every_) == 0) dump_frame();
    if (frame_sink_ && stats_.vblanks % uint64_t(sink_every_) == 0) {
      int w = 0, h = 0;
      uint64_t buffer = 0;
      int shown = -1;
      if (device_sink_ && gs_.display_on_device(buffer, w, h)) shown = device_sink_(buffer, w, h);
      if (shown == 0) quit_requested_ = true;
      if (shown < 0 && gs_.read_display(frame_rgba_, w, h, /*late=*/true)) {
        if (!frame_sink_(frame_rgba_.data(), w, h)) quit_requested_ = true;
      }
    }
  }
  if (quit_requested_ && !in_interrupt_) request_exit(0);
  poll_timers(now_cycles());
  deliver_pending();
  // SIF packets from the virtual IOP arrive as SIF0 (DMAC channel 5) completions.
  // They are delivered at the end of the syscall that sent the request, since
  // libsif may busy-wait on their effects without making another syscall.
  if (sif_.has_pending()) {
    while (sif_.deliver_one()) raise_dmac(5);
  }
  // Alarms (one-shot).
  for (auto it = alarms_.begin(); it != alarms_.end();) {
    if (it->second.due_hsync > now) { ++it; continue; }
    const Alarm a = it->second;
    it = alarms_.erase(it);
    run_handler(a.func, a.gp, uint32_t(a.id), a.time, a.arg);
  }
}

bool Kernel::interrupts_enabled() const {
  // Interrupts reach the guest only between instructions of thread code that
  // has them enabled (Status.EIE and IE); otherwise they stay pending, as the
  // INTC/DMAC status bits do on hardware.
  return !in_interrupt_ && (c_.cop0[12] & 0x10001u) == 0x10001u;
}

void Kernel::deliver_pending() {
  while (interrupts_enabled() && (intc_pending_ || dmac_pending_)) {
    if (intc_pending_) {
      const int cause = __builtin_ctz(intc_pending_);
      intc_pending_ &= intc_pending_ - 1;
      raise_intc(cause);
    } else {
      const int ch = __builtin_ctz(dmac_pending_);
      dmac_pending_ &= dmac_pending_ - 1;
      raise_dmac(ch);
    }
  }
}

void Kernel::raise_intc(int cause) {
  if (!(intc_mask_ & (1u << cause))) return;
  if (!interrupts_enabled()) {
    intc_pending_ |= 1u << cause;
    return;
  }
  for (const Handler& h : std::vector<Handler>(intc_handlers_)) {
    if (h.cause != cause || !h.enabled) continue;
    ++stats_.interrupts;
    run_handler(h.func, h.gp, uint32_t(cause), h.arg, 0);
  }
}

void Kernel::raise_dmac(int channel) {
  if (!(dmac_mask_ & (1u << channel))) return;
  if (!interrupts_enabled()) {
    dmac_pending_ |= 1u << channel;
    return;
  }
  for (const Handler& h : std::vector<Handler>(dmac_handlers_)) {
    if (h.cause != channel || !h.enabled) continue;
    ++stats_.interrupts;
    run_handler(h.func, h.gp, uint32_t(channel), h.arg, 0);
  }
}

void Kernel::run_handler(uint32_t func, uint32_t gp, uint32_t a0, uint32_t a1, uint32_t a2) {
  ThreadRegs saved;
  save_regs(saved);
  const bool was = in_interrupt_;
  if (!was) handler_cycles_ = now_cycles();
  in_interrupt_ = true;
  c_.gpr[GP].sd[0] = sem::sext32(gp);
  c_.gpr[SP].sd[0] = sem::sext32(kInterruptStackTop - 0x100);
  c_.cop0[12] = kHandlerStatus;
  c_.gpr[A0].sd[0] = sem::sext32(a0);
  c_.gpr[A1].sd[0] = sem::sext32(a1);
  c_.gpr[A2].sd[0] = sem::sext32(a2);
  rt::call(c_, func);
  in_interrupt_ = was;
  load_regs(saved);
}

// ---------------------------------------------------------------------------
// Syscall entry
// ---------------------------------------------------------------------------

void Kernel::syscall(Context& c, uint32_t pc) {
  ++stats_.syscalls;
  if (deterministic_) virt_cycles_ += kDeterministicSyscallCycles;
  const int num = int(int16_t(c.gpr[V1].uw[0] & 0xFFFF));
  const uint32_t a0 = c.gpr[A0].uw[0], a1 = c.gpr[A1].uw[0], a2 = c.gpr[A2].uw[0], a3 = c.gpr[A3].uw[0],
                 t0 = c.gpr[T0].uw[0];
  if (trace_syscalls) {
    const char* name = syscall_name(num < 0 ? -num : num);
    std::fprintf(stderr, "[kernel] thread %d: %s%s (0x%x) a0=%08x a1=%08x a2=%08x a3=%08x at %08x\n", current_,
                 num < 0 ? "i" : "", name ? name : "?", num < 0 ? -num : num, a0, a1, a2, a3, pc);
  }
  const int64_t r = dispatch(num, a0, a1, a2, a3, t0);
  c.gpr[V0].sd[0] = r;
  if (!in_interrupt_) {
    poll_events(false);
    if (need_resched_) reschedule();
  }
}

void Kernel::vu0_callms(Context&, uint32_t addr) {
  vu::vu0_run(c_, addr);
}

void Kernel::poll(Context&) {
  // Deterministic clock: every poll (a few thousand backward branches or
  // interpreted instructions) stands for a fixed amount of guest time.
  if (deterministic_) virt_cycles_ += kDeterministicPollCycles;
  if (in_interrupt_) return;
  poll_events(false);
  if (need_resched_) reschedule();
}

int64_t Kernel::dispatch(int num, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t t0) {
  const bool isr = num < 0;
  const int n = isr ? -num : num;
  // Handlers installed with SetSyscall live in a table in kernel memory, where
  // libkernel also looks for them (it scans for the table to patch the BIOS).
  if (num > 0 && num < int(kSyscallTableEntries)) {
    if (const uint32_t h = mem::read<uint32_t>(c_, kSyscallTable + uint32_t(num) * 4)) {
      rt::call(c_, h);
      return c_.gpr[V0].sd[0];
    }
  }

  switch (n) {
    case 0x01:  // ResetEE
      return 0;
    case 0x02:  // SetGsCrt(interlace, mode, ffmd)
      std::fprintf(stderr, "[kernel] SetGsCrt interlace=%u mode=0x%x ffmd=%u\n", a0, a1, a2);
      return 0;
    case 0x04:  // Exit
      std::fprintf(stderr, "[kernel] Exit(%d)\n", int(a0));
      request_exit(int(a0));

    // Interrupt and DMA handlers.
    case 0x10: case 0x12: {  // AddIntcHandler / AddDmacHandler(cause, func, next, arg)
      Handler h;
      h.id = next_handler_id_++;
      h.cause = int(a0);
      h.func = a1;
      h.arg = a3;
      h.gp = c_.gpr[GP].uw[0];
      auto& list = n == 0x10 ? intc_handlers_ : dmac_handlers_;
      if (int32_t(a2) < 0) list.push_back(h);  // next = -1: append
      else list.insert(list.begin(), h);
      return h.id;
    }
    case 0x11: case 0x13: {  // Remove*Handler(cause, id)
      auto& list = n == 0x11 ? intc_handlers_ : dmac_handlers_;
      std::erase_if(list, [&](const Handler& h) { return h.id == int(a1); });
      return 0;
    }
    case 0x5c: case 0x5d: case 0x5e: case 0x5f: {  // Enable/Disable Intc/Dmac handler(cause, id)
      auto& list = n <= 0x5d ? intc_handlers_ : dmac_handlers_;
      for (Handler& h : list)
        if (h.id == int(a1)) h.enabled = (n == 0x5c || n == 0x5e);
      return 0;
    }
    case 0x14: case 0x1a: {  // _EnableIntc
      const bool was = intc_mask_ & (1u << a0);
      intc_mask_ |= 1u << a0;
      return was ? 0 : 1;
    }
    case 0x15: case 0x1b: {  // _DisableIntc
      const bool was = intc_mask_ & (1u << a0);
      intc_mask_ &= ~(1u << a0);
      return was ? 1 : 0;
    }
    case 0x16: case 0x1c: {  // _EnableDmac
      const bool was = dmac_mask_ & (1u << a0);
      dmac_mask_ |= 1u << a0;
      return was ? 0 : 1;
    }
    case 0x17: case 0x1d: {  // _DisableDmac
      const bool was = dmac_mask_ & (1u << a0);
      dmac_mask_ &= ~(1u << a0);
      return was ? 1 : 0;
    }

    // Alarms: SetAlarm(time in hsyncs, handler(id, time, arg), arg).
    case 0xfc: case 0xfd: case 0x18: case 0x1e: {
      Alarm a;
      a.id = next_alarm_id_++;
      a.time = uint16_t(a0);
      a.due_hsync = now_hsync() + a0;
      a.func = a1;
      a.arg = a2;
      a.gp = c_.gpr[GP].uw[0];
      alarms_[a.id] = a;
      return a.id;
    }
    case 0xfe: case 0xff: case 0x19: case 0x1f:
      return alarms_.erase(int(a0)) ? 0 : kError;

    // Threads.
    case 0x20: return create_thread(a0);
    case 0x21: {  // DeleteThread
      auto it = threads_.find(int(a0));
      if (it == threads_.end() || it->second->state != ThreadState::Dormant || int(a0) == current_) return kError;
      if (it->second->fiber) dead_fibers_.push_back(std::move(it->second->fiber));
      threads_.erase(it);
      return 0;
    }
    case 0x22: return start_thread(int(a0), a1);
    case 0x23: exit_thread(); return 0;
    case 0x24: exit_thread(); return 0;  // ExitDeleteThread (the record stays; harmless)
    case 0x25: case 0x26: {              // TerminateThread
      auto it = threads_.find(int(a0));
      if (it == threads_.end() || int(a0) == current_) return kError;
      Thread& t = *it->second;
      for (auto& [sid, s] : semas_) std::erase(s.waiters, t.id);
      t.state = ThreadState::Dormant;
      t.wait = WaitKind::None;
      return 0;
    }
    case 0x27: case 0x28: return 0;  // Disable/EnableDispatchThread
    case 0x29: case 0x2a: {          // ChangeThreadPriority(id, prio)
      const int id = a0 == 0 ? current_ : int(a0);
      auto it = threads_.find(id);
      if (it == threads_.end()) return kError;
      const int old = it->second->priority;
      it->second->priority = int(a1);
      need_resched_ = true;
      return old;
    }
    case 0x2b: case 0x2c: {  // RotateThreadReadyQueue(prio)
      Thread& cur = *current();
      if (cur.priority == int(a0) && !isr) {
        cur.ready_seq = ready_seq_++;
        // Let another thread of the same priority run.
        Thread* other = nullptr;
        for (auto& [id, t] : threads_)
          if (t.get() != &cur && t->state == ThreadState::Ready && t->priority == int(a0) &&
              (!other || t->ready_seq < other->ready_seq))
            other = t.get();
        if (other) switch_to(*other);
      } else {
        for (auto& [id, t] : threads_)
          if (t->state == ThreadState::Ready && t->priority == int(a0)) t->ready_seq = ready_seq_++;
        need_resched_ = true;
      }
      return 0;
    }
    case 0x2f: return current_;  // GetThreadId
    case 0x30: case 0x31: {      // ReferThreadStatus(id, ee_thread_status_t*)
      const int id = a0 == 0 ? current_ : int(a0);
      auto it = threads_.find(id);
      if (it == threads_.end()) return kError;
      const Thread& t = *it->second;
      int status = 0;
      switch (t.state) {
        case ThreadState::Ready: status = t.id == current_ ? 0x01 : 0x02; break;
        case ThreadState::Waiting: status = 0x04; break;
        case ThreadState::Suspended: status = 0x08; break;
        case ThreadState::WaitSuspended: status = 0x0C; break;
        case ThreadState::Dormant: status = 0x10; break;
      }
      if (a1) {
        // ee_thread_status_t: status, func, stack, stack_size, gp_reg,
        // initial_priority, current_priority, attr, option, waitType, waitId, wakeupCount
        const uint32_t f[12] = {uint32_t(status), t.entry, t.stack, t.stack_size, t.gp, uint32_t(t.init_priority),
                                uint32_t(t.priority), 0, 0, uint32_t(t.wait == WaitKind::Sleep ? 1 : t.wait == WaitKind::Sema ? 2 : 0),
                                uint32_t(t.wait_id), uint32_t(t.wakeup_count)};
        for (int i = 0; i < 12; ++i) mem::write<uint32_t>(c_, a1 + i * 4, f[i]);
      }
      return status;
    }
    case 0x32: return sleep_thread();
    case 0x33: case 0x34: return wakeup_thread(int(a0), isr);
    case 0x35: case 0x36: {  // CancelWakeupThread
      const int id = a0 == 0 ? current_ : int(a0);
      auto it = threads_.find(id);
      if (it == threads_.end()) return kError;
      const int n_wake = it->second->wakeup_count;
      it->second->wakeup_count = 0;
      return n_wake;
    }
    case 0x37: case 0x38: {  // SuspendThread
      auto it = threads_.find(int(a0));
      if (it == threads_.end() || int(a0) == current_) return kError;
      Thread& t = *it->second;
      if (t.state == ThreadState::Ready) t.state = ThreadState::Suspended;
      else if (t.state == ThreadState::Waiting) t.state = ThreadState::WaitSuspended;
      return 0;
    }
    case 0x39: case 0x3a: {  // ResumeThread
      auto it = threads_.find(int(a0));
      if (it == threads_.end()) return kError;
      Thread& t = *it->second;
      if (t.state == ThreadState::Suspended) make_ready(t);
      else if (t.state == ThreadState::WaitSuspended) t.state = ThreadState::Waiting;
      return 0;
    }

    // Boot-time setup called by crt0.
    case 0x3c: {  // SetupThread(gp, stack, stack_size, args, root)
      const uint32_t size = a2;
      const uint32_t base = int32_t(a1) == -1 ? kMemSize - size : a1;
      Thread& t = *current();
      t.stack = base;
      t.stack_size = size;
      t.gp = a0;
      // args: { int argc; char* argv[16]; char payload[256]; }
      if (a3) {
        const uint32_t payload = a3 + 4 + 16 * 4;
        const std::string& s = boot_path_;
        const size_t len = std::min<size_t>(s.size(), 255);
        for (size_t i = 0; i < len; ++i) mem::write<uint8_t>(c_, payload + uint32_t(i), uint8_t(s[i]));
        mem::write<uint8_t>(c_, payload + uint32_t(len), 0);
        mem::write<uint32_t>(c_, a3, 1);
        mem::write<uint32_t>(c_, a3 + 4, payload);
      }
      return base + size - kThreadContextSize;
    }
    case 0x3d: {  // SetupHeap(start, size)
      heap_end_ = int32_t(a1) == -1 ? current()->stack : a0 + a1;
      return heap_end_;
    }
    case 0x3e: return heap_end_;  // EndOfHeap

    // Semaphores.
    case 0x40: {  // CreateSema(ee_sema_t*): count, max_count, init_count, wait_threads, attr, option
      Semaphore s;
      s.id = next_sema_id_++;
      s.init_count = int(mem::read<uint32_t>(c_, a0 + 8));
      s.max_count = int(mem::read<uint32_t>(c_, a0 + 4));
      s.count = s.init_count;
      s.attr = mem::read<uint32_t>(c_, a0 + 16);
      s.option = mem::read<uint32_t>(c_, a0 + 20);
      semas_[s.id] = s;
      return s.id;
    }
    case 0x41: case 0x49: {  // DeleteSema
      auto it = semas_.find(int(a0));
      if (it == semas_.end()) return kError;
      for (int tid : it->second.waiters) {
        auto t = threads_.find(tid);
        if (t != threads_.end()) make_ready(*t->second);
      }
      semas_.erase(it);
      return int(a0);
    }
    case 0x42: return signal_sema(int(a0), false);
    case 0x43: return signal_sema(int(a0), true);
    case 0x44: return wait_sema(int(a0));
    case 0x45: case 0x46: {  // PollSema
      auto it = semas_.find(int(a0));
      if (it == semas_.end() || it->second.count <= 0) return kError;
      --it->second.count;
      return int(a0);
    }
    case 0x47: case 0x48: {  // ReferSemaStatus(id, ee_sema_t*)
      auto it = semas_.find(int(a0));
      if (it == semas_.end()) return kError;
      const Semaphore& s = it->second;
      const uint32_t f[6] = {uint32_t(s.count), uint32_t(s.max_count), uint32_t(s.init_count),
                             uint32_t(s.waiters.size()), s.attr, s.option};
      for (int i = 0; i < 6; ++i) mem::write<uint32_t>(c_, a1 + i * 4, f[i]);
      return int(a0);
    }

    // System configuration.
    case 0x4b: mem::write<uint32_t>(c_, a0, 1u << 16); return 0;  // GetOsdConfigParam: English
    case 0x6f: mem::write<uint32_t>(c_, a0, 0); return 0;         // GetOsdConfigParam2
    case 0x4a: case 0x6e: return 0;                                 // SetOsdConfigParam(2)
    case 0x64: case 0x68: case 0x60: case 0x61: case 0x62: return 0;  // caches
    case 0x70: return int64_t(gs_imr_);                                 // GsGetIMR
    case 0x71: { const uint64_t old = gs_imr_; gs_imr_ = a0; return int64_t(old); }  // GsPutIMR
    case 0x73: vsync_flag_ptr_ = a0; vsync_csr_ptr_ = a1; return 0;  // SetVSyncFlag
    case 0x74:  // SetSyscall(num, handler): stored in the guest-visible syscall table
      if (a0 < kSyscallTableEntries) mem::write<uint32_t>(c_, kSyscallTable + a0 * 4, a1);
      return 0;
    case 0x75: {  // _print(fmt, ...): print the format string only
      std::string s;
      for (uint32_t p = a0; s.size() < 512; ++p) {
        const char ch = char(mem::read<uint8_t>(c_, p));
        if (!ch) break;
        s += ch;
      }
      std::fprintf(stderr, "[ee print] %s", s.c_str());
      return 0;
    }
    case 0x7c: {  // Deci2Call: no debugger attached, but kputs (0x10) goes to the console
      if (a0 == 0x10) {
        const uint32_t str = mem::read<uint32_t>(c_, a1);
        std::string text;
        for (uint32_t p = str; text.size() < 1024; ++p) {
          const char ch = char(mem::read<uint8_t>(c_, p));
          if (!ch) break;
          text += ch;
        }
        std::fprintf(stderr, "[tty] %s", text.c_str());
        return 0;
      }
      return kError;
    }
    case 0x7d: return 0;          // PSMode
    case 0x7e: return 0;          // MachineType: retail
    case 0x7f: return kMemSize;   // GetMemorySize
    case 0x63: case 0x67: return c_.cop0[a0 & 31];  // GetCop0

    // SIF (EE <-> IOP), answered by the virtual IOP.
    case 0x76: return sif_.dma_stat(a0);
    case 0x77: {
      if (sif_.trace) std::fprintf(stderr, "[sif] SetDma from thread %d ra %08x\n", current_, c_.gpr[31].uw[0]);
      return sif_.set_dma(a0, a1);
    }
    case 0x78: return 0;  // SifSetDChain: SIF0 receive is always armed
    case 0x79: sif_.set_reg(a0, a1); return 1;
    case 0x7a: return sif_.get_reg(a0);

    default: {
      const char* name = syscall_name(n);
      std::fprintf(stderr, "[kernel] unimplemented syscall %s%s (0x%x) a0=%08x a1=%08x a2=%08x a3=%08x t0=%08x\n",
                   isr ? "i" : "", name ? name : "?", n, a0, a1, a2, a3, t0);
      return 0;
    }
  }
}

// ---------------------------------------------------------------------------
// Thread syscalls
// ---------------------------------------------------------------------------

// True when the code at entry is nothing but nops and a branch back to entry
// (with a nop in its delay slot): an idle thread that only burns time.
static bool is_spin_loop(Context& c, uint32_t entry) {
  for (uint32_t a = entry; a < entry + 64 * 4; a += 4) {
    if (!mem::host_ptr(c, a)) return false;
    const uint32_t w = mem::read<uint32_t>(c, a);
    if (w == 0) continue;
    const bool branch_always = (w >> 16) == 0x1000;  // beq zero, zero
    const uint32_t target = a + 4 + uint32_t(int32_t(int16_t(w & 0xFFFF)) * 4);
    return branch_always && target == entry && mem::read<uint32_t>(c, a + 4) == 0;
  }
  return false;
}

int Kernel::create_thread(uint32_t p) {
  // ee_thread_t: status, func, stack, stack_size, gp_reg, initial_priority, current_priority, attr, option
  auto t = std::make_unique<Thread>();
  t->id = next_thread_id_++;
  t->entry = mem::read<uint32_t>(c_, p + 4);
  t->stack = mem::read<uint32_t>(c_, p + 8);
  t->stack_size = mem::read<uint32_t>(c_, p + 12);
  t->gp = mem::read<uint32_t>(c_, p + 16);
  t->init_priority = t->priority = int(mem::read<uint32_t>(c_, p + 20));
  t->state = ThreadState::Dormant;
  t->spins = is_spin_loop(c_, t->entry);
  const int id = t->id;
  std::fprintf(stderr, "[kernel] CreateThread %d: entry=%08x stack=%08x+%x prio=%d%s\n", id, t->entry, t->stack,
               t->stack_size, t->priority, t->spins ? " (idle loop)" : "");
  threads_[id] = std::move(t);
  return id;
}

int Kernel::start_thread(int id, uint32_t arg) {
  auto it = threads_.find(id);
  if (it == threads_.end() || it->second->state != ThreadState::Dormant) return kError;
  Thread& t = *it->second;
  std::memset(&t.regs, 0, sizeof t.regs);
  t.regs.gpr[A0].sd[0] = sem::sext32(arg);
  t.regs.gpr[GP].sd[0] = sem::sext32(t.gp);
  t.regs.status = kThreadStatus;
  t.regs.gpr[SP].sd[0] = sem::sext32(t.stack + t.stack_size - kThreadContextSize);
  t.priority = t.init_priority;
  t.wakeup_count = 0;
  if (t.fiber) dead_fibers_.push_back(std::move(t.fiber));
  t.fiber = host::Fiber::create([this, id] { thread_main(id); });
  make_ready(t);
  return id;
}

void Kernel::exit_thread() {
  Thread& t = *current();
  t.state = ThreadState::Dormant;
  t.wait = WaitKind::None;
  std::fprintf(stderr, "[kernel] thread %d exited\n", t.id);
  // The fiber is not resumed again (StartThread makes a new one).
  reschedule();
  std::fprintf(stderr, "[kernel] dormant thread resumed\n");
  std::abort();
}

int Kernel::sleep_thread() {
  Thread& t = *current();
  if (t.wakeup_count > 0) {
    --t.wakeup_count;
    return t.id;
  }
  block_current(WaitKind::Sleep, 0);
  return t.id;
}

int Kernel::wakeup_thread(int id, bool from_isr) {
  auto it = threads_.find(id);
  if (it == threads_.end() || (id == current_ && !from_isr)) return kError;
  Thread& t = *it->second;
  if (t.wait == WaitKind::Sleep && (t.state == ThreadState::Waiting || t.state == ThreadState::WaitSuspended)) {
    if (t.state == ThreadState::Waiting) make_ready(t);
    else { t.state = ThreadState::Suspended; t.wait = WaitKind::None; }
  } else {
    ++t.wakeup_count;
  }
  return id;
}

int Kernel::wait_sema(int id) {
  auto it = semas_.find(id);
  if (it == semas_.end()) return int(kError);
  if (it->second.count > 0) {
    --it->second.count;
    return id;
  }
  it->second.waiters.push_back(current_);
  block_current(WaitKind::Sema, id);
  return semas_.count(id) ? id : int(kError);  // deleted while waiting
}

int Kernel::signal_sema(int id, bool from_isr) {
  auto it = semas_.find(id);
  if (it == semas_.end()) return int(kError);
  Semaphore& s = it->second;
  if (!s.waiters.empty()) {
    const int tid = s.waiters.front();
    s.waiters.erase(s.waiters.begin());
    auto t = threads_.find(tid);
    if (t != threads_.end()) {
      if (t->second->state == ThreadState::WaitSuspended) {
        t->second->state = ThreadState::Suspended;
        t->second->wait = WaitKind::None;
      } else {
        make_ready(*t->second);
      }
    }
  } else {
    if (s.count >= s.max_count) return int(kError);  // full, as the BIOS reports
    ++s.count;
  }
  (void)from_isr;
  return id;
}

// ---------------------------------------------------------------------------
// Hardware registers (placeholder until the DMAC/GS/VIF models exist)
// ---------------------------------------------------------------------------

namespace {
// DMAC channel register blocks: CHCR at +0x00, MADR +0x10, QWC +0x20, TADR +0x30.
int dma_channel(uint32_t phys) {
  switch (phys & ~0xFFu) {
    case 0x10008000: return 0;  // VIF0
    case 0x10009000: return 1;  // VIF1
    case 0x1000A000: return 2;  // GIF
    case 0x1000B000: return 3;  // IPU_FROM
    case 0x1000B400: return 4;  // IPU_TO
    case 0x1000C000: return 5;  // SIF0
    case 0x1000C400: return 6;  // SIF1
    case 0x1000C800: return 7;  // SIF2
    case 0x1000D000: return 8;  // SPR_FROM
    case 0x1000D400: return 9;  // SPR_TO
    default: return -1;
  }
}
constexpr uint32_t kDStat = 0x1000E010;
constexpr uint32_t kGsCsr = 0x12001000;
constexpr uint32_t kGifMode = 0x10003010;
constexpr uint32_t kGifStat = 0x10003020;
constexpr uint32_t kVif1Fifo = 0x10005000;
constexpr uint32_t kVif0Fifo = 0x10004000;
constexpr uint32_t kGifFifo = 0x10006000;
constexpr uint32_t kVu0Micro = 0x11000000;  // 4 KB, EE-mapped
constexpr uint32_t kVu0Data = 0x11004000;   // 4 KB, EE-mapped
constexpr uint32_t kVu1Micro = 0x11008000;  // 16 KB
constexpr uint32_t kVu1Data = 0x1100C000;   // 16 KB

}  // namespace

uint32_t Kernel::dma_qword_addr(uint32_t addr) const {
  // Bit 31 selects the scratchpad.
  return (addr & 0x80000000u) ? 0x70000000u | (addr & 0x3FF0) : addr & 0x01FFFFF0u;
}

template <typename Sink>
uint64_t Kernel::dma_walk(uint32_t base, uint32_t chcr, Sink sink, bool whole_tag) {
  uint64_t moved = 0;
  const bool observe = base == 0x10009000u && vif1_tag_observer_;  // VIF1
  uint32_t watch = 0;  // the address the VIF1 observer wants to see in the data
  auto data = [&](uint32_t addr, uint32_t qwc) {
    for (uint32_t i = 0; i < qwc; ++i) {
      if (observe && watch && !(addr & 0x80000000u) && (addr & 0x01FFFFF0u) + i * 16 == watch)
        watch = vif1_tag_observer_(watch);
      uint32_t q[4];
      const uint32_t a = dma_qword_addr(addr) + i * 16;
      for (int k = 0; k < 4; ++k) q[k] = mem::read<uint32_t>(c_, a + uint32_t(k) * 4);
      sink(q, 4);
    }
    moved += qwc;
  };
  const uint32_t mode = (chcr >> 2) & 3;
  if (mode == 0) {  // normal
    data(uint32_t(hw_regs_[base + 0x10]), uint32_t(hw_regs_[base + 0x20]) & 0xFFFF);
    return moved;
  }
  if (mode != 1) {
    std::fprintf(stderr, "[dma] channel at %08x: mode %u not supported\n", base, mode);
    return 0;
  }
  const bool tte = (chcr >> 6) & 1, tie = (chcr >> 7) & 1;
  // Normal-mode data left in QWC is sent before the first tag.
  if (uint32_t qwc = uint32_t(hw_regs_[base + 0x20]) & 0xFFFF) data(uint32_t(hw_regs_[base + 0x10]), qwc);
  uint32_t tadr = uint32_t(hw_regs_[base + 0x30]);
  uint32_t asr[2];
  int asp = 0;
  for (int guard = 0; guard < 1 << 20; ++guard) {
    if (observe) watch = vif1_tag_observer_(tadr);
    const uint32_t ta = dma_qword_addr(tadr);
    uint32_t tag[4];
    for (int k = 0; k < 4; ++k) tag[k] = mem::read<uint32_t>(c_, ta + uint32_t(k) * 4);
    const uint32_t qwc = tag[0] & 0xFFFF, id = (tag[0] >> 28) & 7, addr = tag[1];
    const bool irq = tag[0] >> 31;
    if (tte) {
      if (whole_tag) sink(tag, 4);  // the scratchpad takes the whole tag
      else sink(tag + 2, 2);        // the VIF takes the upper half
    }
    bool end = false;
    switch (id) {
      case 0: data(addr, qwc); end = true; break;                        // refe
      case 1: data(tadr + 16, qwc); tadr = tadr + 16 + qwc * 16; break;  // cnt
      case 2: data(tadr + 16, qwc); tadr = addr; break;                  // next
      case 3: case 4: data(addr, qwc); tadr += 16; break;                // ref/refs
      case 5:                                                            // call
        data(tadr + 16, qwc);
        if (asp < 2) asr[asp++] = tadr + 16 + qwc * 16;
        tadr = addr;
        break;
      case 6:  // ret
        data(tadr + 16, qwc);
        if (asp > 0) tadr = asr[--asp];
        else end = true;
        break;
      default: data(tadr + 16, qwc); end = true; break;  // end
    }
    if (end || (irq && tie)) break;
  }
  hw_regs_[base + 0x30] = tadr;
  return moved;
}

// Scratchpad DMA. SADR (base + 0x80) is the scratchpad offset; MADR and the
// tags address main memory. Channel 9 (to SPR) walks a source chain like the
// VIF channels; channel 8 (from SPR) reads destination-chain tags from the
// scratchpad stream itself.
void Kernel::dma_spr(int ch, uint32_t base, uint32_t chcr) {
  uint32_t sadr = uint32_t(hw_regs_[base + 0x80]) & 0x3FF0;
  if (ch == 9) {
    dma_walk(base, chcr, [&](const uint32_t* words, int n) {
      std::memcpy(c_.scratch + sadr, words, size_t(n) * 4);
      sadr = (sadr + uint32_t(n) * 4) & 0x3FFF;
    }, true);
    hw_regs_[base + 0x80] = sadr;
    return;
  }
  auto copy_out = [&](uint32_t madr, uint32_t qwc) {
    if (spr_copy_observer_ && qwc) spr_copy_observer_(sadr, dma_qword_addr(madr), qwc);
    for (uint32_t i = 0; i < qwc; ++i) {
      const uint32_t a = dma_qword_addr(madr) + i * 16;
      for (int k = 0; k < 4; ++k) {
        uint32_t w;
        std::memcpy(&w, c_.scratch + ((sadr + uint32_t(k) * 4) & 0x3FFF), 4);
        mem::write<uint32_t>(c_, a + uint32_t(k) * 4, w);
      }
      sadr = (sadr + 16) & 0x3FF0;
    }
  };
  const uint32_t mode = (chcr >> 2) & 3;
  uint32_t madr = uint32_t(hw_regs_[base + 0x10]);
  if (uint32_t qwc = uint32_t(hw_regs_[base + 0x20]) & 0xFFFF) {
    copy_out(madr, qwc);
    madr += qwc * 16;
  }
  if (mode == 1) {
    for (int guard = 0; guard < 1 << 16; ++guard) {
      uint32_t tag[4];
      std::memcpy(tag, c_.scratch + sadr, 16);
      sadr = (sadr + 16) & 0x3FF0;
      const uint32_t qwc = tag[0] & 0xFFFF, id = (tag[0] >> 28) & 7;
      madr = tag[1];
      copy_out(madr, qwc);
      madr += qwc * 16;
      if (id == 7 || ((tag[0] >> 31) && ((chcr >> 7) & 1))) break;  // end, or IRQ with TIE
    }
  }
  hw_regs_[base + 0x10] = madr;
  hw_regs_[base + 0x80] = sadr;
}

// FINISH and SIGNAL raised by GS register writes set their CSR flags and,
// unless masked in IMR, the GS interrupt.
void Kernel::gs_events() {
  bool irq = false;
  if (gs_.take_finish()) {
    gs_csr_ |= 0x2;
    irq |= !(gs_imr_ & 0x200);
  }
  if (gs_.take_signal()) {
    gs_csr_ |= 0x1;
    irq |= !(gs_imr_ & 0x100);
  }
  if (irq) raise_intc(kIntcGs);
}

void Kernel::dump_frame() {
  std::vector<uint32_t> rgba;
  int w = 0, h = 0;
  if (!gs_.read_display(rgba, w, h)) return;
  char name[64];
  std::snprintf(name, sizeof name, "/frame_%06llu.ppm",
                (unsigned long long)(frame_from_ ? stats_.vblanks : frames_dumped_++));
  FILE* f = std::fopen((frame_dir_ + name).c_str(), "wb");
  if (!f) return;
  std::fprintf(f, "P6\n%d %d\n255\n", w, h);
  std::vector<uint8_t> row(size_t(w) * 3);
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      const uint32_t p = rgba[size_t(y) * size_t(w) + size_t(x)];
      row[size_t(x) * 3] = uint8_t(p);
      row[size_t(x) * 3 + 1] = uint8_t(p >> 8);
      row[size_t(x) * 3 + 2] = uint8_t(p >> 16);
    }
    std::fwrite(row.data(), 1, row.size(), f);
  }
  std::fclose(f);
}

void Kernel::vif1_fifo_word(uint32_t w) { vif1_.write_word(w); }

vu::Vif::Config Kernel::vif_config(int unit) {
  vu::Vif::Config cfg;
  cfg.unit = unit;
  if (unit == 0) {
    cfg.data = c_.vu0_mem;
    cfg.data_size = sizeof c_.vu0_mem;
    cfg.micro = c_.vu0_micro;
    cfg.micro_size = sizeof c_.vu0_micro;
    cfg.run = [this](uint32_t start) { vu::vu0_run(c_, start); };
    cfg.resume_pc = [this] { return c_.vu0_tpc; };
  } else {
    cfg.data = vu1_mem_;
    cfg.data_size = sizeof vu1_mem_;
    cfg.micro = vu1_micro_;
    cfg.micro_size = sizeof vu1_micro_;
    cfg.micro_gen = &vu1_micro_gen_;
    cfg.run = [this](uint32_t start) { vu1_run(start); };
    cfg.resume_pc = [this] { return vu1_tpc_; };
    cfg.direct = [this](const uint32_t* w, size_t n) { gif_.write(2, w, n); };
    cfg.mskpath3 = [this](bool masked) { path3_mask(masked); };
    cfg.flusha = [this] {
      if (!path3_vif_mask_) path3_pump(false);
    };
  }
  return cfg;
}

// VU1 runs with its own registers swapped into the COP2 slots of Context.
void Kernel::vu1_run(uint32_t start) {
  vu::VuUnit u;
  u.index = 1;
  u.data = vu1_mem_;
  u.data_size = sizeof vu1_mem_;
  u.micro = vu1_micro_;
  u.micro_size = sizeof vu1_micro_;
  u.micro_gen = &vu1_micro_gen_;
  u.top = vif1_.top();
  u.itop = vif1_.itop();
  u.xgkick = [this](uint32_t addr) { gif_.kick(1, vu1_mem_, sizeof vu1_mem_, addr); };
  vu1_regs_.swap(c_);
  vu::vu_run(c_, u, start, &vu1_tpc_);
  vu1_regs_.swap(c_);
  ++vu1_programs_;
}

uint32_t Kernel::gif_stat() {
  // No GIF model yet. M3P mirrors the masks; FQC shows a full FIFO for a few
  // reads after a path 3 transfer starts, then the FIFO is empty and idle,
  // and while a transfer is held by the PATH3 mask.
  uint32_t v = 0;
  if (gif_fifo_reads_) {
    --gif_fifo_reads_;
    v |= 16u << 24;            // FQC
    v |= (3u << 10) | (1u << 9);  // APATH = path 3, OPH
  }
  if (path3_pos_ < path3_queue_.size()) {
    // A PATH3 transfer is held by the mask: its data waits in the FIFO.
    v |= 16u << 24;  // FQC
    v |= 1u << 6;    // P3Q
  }
  if (gif_mode_ & 1) v |= 1;                                // M3R
  if (path3_vif_mask_ || (gif_mode_ & 1)) v |= 2;          // M3P
  return v;
}

uint64_t Kernel::mmio_read(Context&, uint32_t phys, int bytes) {
  const uint32_t reg = bytes == 8 ? phys & ~7u : phys & ~3u;
  if (reg >= 0x10000000 && reg < 0x10002000) return timer_read(reg);
  if (reg == kGifStat) return gif_stat();
  if ((phys & ~0x3FFFu) == kVu1Micro || (phys & ~0x3FFFu) == kVu1Data) {
    const uint8_t* mem = (phys & ~0x3FFFu) == kVu1Micro ? vu1_micro_ : vu1_mem_;
    uint64_t v = 0;
    std::memcpy(&v, mem + (phys & 0x3FFF), size_t(bytes));
    return v;
  }
  if ((phys & ~0xFFFu) == kVu0Micro || (phys & ~0xFFFu) == kVu0Data) {
    const uint8_t* mem = (phys & ~0xFFFu) == kVu0Micro ? c_.vu0_micro : c_.vu0_mem;
    uint64_t v = 0;
    std::memcpy(&v, mem + (phys & 0xFFF), size_t(bytes));
    return v;
  }
  if (phys >= 0x12000000 && phys < 0x12001000) return gs_.priv((phys & 0xFFF) >> 4);
  if (reg == kGsCsr) {
    // Code that polls CSR (waiting for a field or VSINT) makes no syscalls,
    // so time has to advance here.
    poll_events(false);
    return gs_csr_;
  }
  const uint64_t v = hw_regs_[reg];
  if (hw_log_count_[reg]++ < 4 && hw_log_total_++ < 2000)
    std::fprintf(stderr, "[hw] read%d  %08x -> %llx\n", bytes * 8, phys, (unsigned long long)v);
  return v;
}

void Kernel::mmio_write(Context&, uint32_t phys, uint64_t value, int bytes) {
  const uint32_t reg = bytes == 8 ? phys & ~7u : phys & ~3u;
  if (hw_log_count_[reg]++ < 4 && hw_log_total_++ < 2000)
    std::fprintf(stderr, "[hw] write%d %08x <- %llx\n", bytes * 8, phys, (unsigned long long)value);

  if (reg >= 0x10000000 && reg < 0x10002000) {
    timer_write(reg, uint32_t(value));
    return;
  }
  if ((phys & ~0x3FFFu) == kVu1Micro || (phys & ~0x3FFFu) == kVu1Data) {
    uint8_t* mem = (phys & ~0x3FFFu) == kVu1Micro ? vu1_micro_ : vu1_mem_;
    if (mem == vu1_micro_) ++vu1_micro_gen_;
    std::memcpy(mem + (phys & 0x3FFF), &value, size_t(bytes));
    return;
  }
  if ((phys & ~0xFFFu) == kVu0Micro || (phys & ~0xFFFu) == kVu0Data) {
    uint8_t* mem = (phys & ~0xFFFu) == kVu0Micro ? c_.vu0_micro : c_.vu0_mem;
    std::memcpy(mem + (phys & 0xFFF), &value, size_t(bytes));
    return;
  }
  if ((reg & ~0xFu) == kVif0Fifo) {
    vif0_.write_word(uint32_t(value));
    if (bytes == 8) vif0_.write_word(uint32_t(value >> 32));
    return;
  }
  if ((reg & ~0xFu) == kVif1Fifo) {
    GsClock gs_clock(*this);
    // 128-bit FIFO writes arrive as two 64-bit halves, low first.
    if (bytes == 8) {
      vif1_fifo_word(uint32_t(value));
      vif1_fifo_word(uint32_t(value >> 32));
    } else {
      vif1_fifo_word(uint32_t(value));
    }
    return;
  }
  if ((reg & ~0xFu) == kGifFifo) {
    GsClock gs_clock(*this);
    gif_.write_word(3, uint32_t(value));
    if (bytes == 8) gif_.write_word(3, uint32_t(value >> 32));
    gs_events();
    return;
  }
  if (phys >= 0x12000000 && phys < 0x12001000) {
    gs_.write_priv((phys & 0xFFF) >> 4, value);
    return;
  }
  if (reg == kGifMode) gif_mode_ = uint32_t(value);
  if (reg == kGsCsr) {
    // Flag bits 0-4 are cleared by writing 1. RESET (bit 9) is not kept.
    gs_csr_ &= ~(value & 0x1F);
    return;
  }
  if (reg == kDStat) {
    // Status bits (0-15) are cleared by writing 1; mask bits (16-31) are toggled.
    const uint32_t old = uint32_t(hw_regs_[reg]), v = uint32_t(value);
    hw_regs_[reg] = ((old & 0xFFFF) & ~(v & 0xFFFF)) | ((old ^ v) & 0xFFFF0000u);
    return;
  }
  const int ch = dma_channel(reg);
  if (ch >= 0 && (reg & 0xFF) == 0 && (value & 0x100)) {
    // A transfer was started. There is no GIF/VIF/IPU model yet, so it
    // completes immediately: STR clears, QWC drains, the channel's D_STAT bit
    // is set and its handlers run.
    ++stats_.dma_transfers;
    if (dma_observer_)
      dma_observer_(ch, uint32_t(value), uint32_t(hw_regs_[reg + 0x10]), uint32_t(hw_regs_[reg + 0x20]),
                    uint32_t(hw_regs_[reg + 0x30]));
    if (ch == 0) {
      // VIF0 is modelled: feed it the transfer.
      dma_walk(reg, uint32_t(value), [this](const uint32_t* words, int n) {
        vif0_.write(words, size_t(n));
      });
    }
    if (ch == 1 && (value & 1)) {  // to VIF1
      GsClock gs_clock(*this);
      dma_walk(reg, uint32_t(value), [this](const uint32_t* words, int n) {
        vif1_.write(words, size_t(n));
      });
      if (!path3_vif_mask_) path3_pump(false);
      gs_events();
    }
    if (ch == 2) {  // GIF path 3 (tags are not transferred)
      dma_walk(reg, uint32_t(value) & ~0x40u, [this](const uint32_t* words, int n) {
        path3_queue_.insert(path3_queue_.end(), words, words + n);
      });
      if (path3_vif_mask_) {
        // Held until VIF1 opens the mask: the channel stays busy.
        path3_base_ = reg;
        hw_regs_[reg] = value;
        return;
      }
      GsClock gs_clock(*this);
      path3_pump(false);
      gs_events();
    }
    if (ch == 8 || ch == 9) dma_spr(ch, reg, uint32_t(value));
    hw_regs_[reg] = value & ~0x100ull;
    hw_regs_[reg + 0x20] = 0;
    hw_regs_[kDStat] |= 1u << ch;
    if (ch == 2) {
      gs_csr_ |= 0x2;  // the GS reports FINISH once a path 3 transfer ends
      gif_fifo_reads_ = 4;
    }
    raise_dmac(ch);
    return;
  }
  hw_regs_[reg] = value;
}

void Kernel::path3_mask(bool masked) {
  if (!masked) {
    path3_vif_mask_ = false;
    path3_window_ = true;
    return;
  }
  // The mask only stops PATH3 between packets: a window that was opened lets
  // the current packet run to its EOP.
  if (path3_window_ && !path3_vif_mask_) path3_pump(true);
  path3_vif_mask_ = true;
}

void Kernel::path3_pump(bool to_eop) {
  path3_window_ = false;
  if (path3_pos_ >= path3_queue_.size()) return;
  GsClock gs_clock(*this);
  path3_pos_ += gif_.write(3, path3_queue_.data() + path3_pos_, path3_queue_.size() - path3_pos_, to_eop);
  if (path3_pos_ >= path3_queue_.size()) {
    path3_queue_.clear();
    path3_pos_ = 0;
    if (path3_base_) path3_done();
  }
  gs_events();
}

// A queued PATH3 transfer has drained: the channel completes as an
// immediate one would.
void Kernel::path3_done() {
  const uint32_t reg = path3_base_;
  path3_base_ = 0;
  hw_regs_[reg] &= ~0x100ull;
  hw_regs_[reg + 0x20] = 0;
  hw_regs_[kDStat] |= 1u << 2;
  gs_csr_ |= 0x2;
  gif_fifo_reads_ = 4;
  raise_dmac(2);
}

void Kernel::breakpoint(Context&, uint32_t pc, uint32_t code) {
  std::fprintf(stderr, "[kernel] break 0x%x at %08x (thread %d)\n", code, pc, current_);
  request_exit(-1);
}

void Kernel::request_exit(int code) {
  exit_code_ = code;
  exited_ = true;
  host::Fiber::switch_to(*current()->fiber, *home_);
  std::abort();  // never resumed
}

}  // namespace ballas::ee
