// SPDX-License-Identifier: GPL-3.0-or-later
#include "ee/kernel.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <thread>

#include "r5900/semantics.h"
#include "runtime/dispatch.h"
#include "runtime/memory.h"

namespace ballas::ee {

namespace {

// Register numbers.
enum : uint32_t { V0 = 2, V1 = 3, A0 = 4, A1 = 5, A2 = 6, A3 = 7, T0 = 8, GP = 28, SP = 29, RA = 31 };

constexpr uint64_t kHsyncPerSecond = 15734;  // NTSC
constexpr uint64_t kHsyncPerFrame = 262;     // one field
constexpr uint32_t kMemSize = 32u << 20;
constexpr uint32_t kInterruptStackTop = 0x000A0000;  // kernel area, unused by games
constexpr uint32_t kThreadContextSize = 0x2A0;       // reserved at the top of each stack
constexpr uint32_t kSyscallTable = 0x80000400;       // user-installed syscall handlers
constexpr uint32_t kSyscallTableEntries = 0x100;

// INTC causes.
constexpr int kIntcVblankStart = 2;
constexpr int kIntcVblankEnd = 3;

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

Kernel::Kernel(Context& c) : c_(c) {}
Kernel::~Kernel() = default;

// ---------------------------------------------------------------------------
// Boot
// ---------------------------------------------------------------------------

int Kernel::run(uint32_t entry, const std::string& boot_path) {
  start_time_ = std::chrono::steady_clock::now();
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
}

void Kernel::load_regs(const ThreadRegs& r) {
  std::memcpy(c_.gpr, r.gpr, sizeof r.gpr);
  c_.hi = r.hi;
  c_.lo = r.lo;
  c_.sa = r.sa;
  std::memcpy(c_.fpr, r.fpr, sizeof r.fpr);
  c_.facc = r.facc;
  c_.fcr31 = r.fcr31;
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
    if (t->state != ThreadState::Ready) continue;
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
    poll_events(true);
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

uint64_t Kernel::now_hsync() const {
  const auto dt = std::chrono::steady_clock::now() - start_time_;
  const uint64_t us = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(dt).count());
  return us * kHsyncPerSecond / 1000000 + idle_hsync_;
}

void Kernel::poll_events(bool idle) {
  if (in_interrupt_) return;
  uint64_t now = now_hsync();
  if (idle) {
    // Nothing can run: jump straight to the next event.
    uint64_t next = next_vblank_;
    for (const auto& [id, a] : alarms_) next = std::min(next, a.due_hsync);
    if (next > now) {
      idle_hsync_ += next - now;
      now = next;
    }
  }
  while (now >= next_vblank_) {
    next_vblank_ += kHsyncPerFrame;
    ++stats_.vblanks;
    if (vsync_flag_ptr_) {
      mem::write<uint32_t>(c_, vsync_flag_ptr_, 1);
      if (vsync_csr_ptr_) mem::write<uint64_t>(c_, vsync_csr_ptr_, hw_regs_[0x12001000]);
    }
    raise_intc(kIntcVblankStart);
    raise_intc(kIntcVblankEnd);
  }
  // Alarms (one-shot).
  for (auto it = alarms_.begin(); it != alarms_.end();) {
    if (it->second.due_hsync > now) { ++it; continue; }
    const Alarm a = it->second;
    it = alarms_.erase(it);
    run_handler(a.func, a.gp, uint32_t(a.id), a.time, a.arg);
  }
}

void Kernel::raise_intc(int cause) {
  if (!(intc_mask_ & (1u << cause))) return;
  for (const Handler& h : std::vector<Handler>(intc_handlers_)) {
    if (h.cause != cause || !h.enabled) continue;
    ++stats_.interrupts;
    run_handler(h.func, h.gp, uint32_t(cause), h.arg, 0);
  }
}

void Kernel::run_handler(uint32_t func, uint32_t gp, uint32_t a0, uint32_t a1, uint32_t a2) {
  ThreadRegs saved;
  save_regs(saved);
  const bool was = in_interrupt_;
  in_interrupt_ = true;
  c_.gpr[GP].sd[0] = sem::sext32(gp);
  c_.gpr[SP].sd[0] = sem::sext32(kInterruptStackTop - 0x100);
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
    case 0x7c: return 0;          // Deci2Call: no debugger
    case 0x7d: return 0;          // PSMode
    case 0x7e: return 0;          // MachineType: retail
    case 0x7f: return kMemSize;   // GetMemorySize
    case 0x63: case 0x67: return c_.cop0[a0 & 31];  // GetCop0

    // SIF (EE <-> IOP). Not connected yet: report and pretend success.
    case 0x76: return kError;  // SifDmaStat: transfer finished
    case 0x77: case 0x78:
      std::fprintf(stderr, "[kernel] SifSetDma(0x%08x, %u) ignored (no IOP yet)\n", a0, a1);
      return 1;
    case 0x79: hw_regs_[0x1000F200 + a0 * 0x10] = a1; return 1;  // SifSetReg
    case 0x7a: {  // SifGetReg
      // SMFLAG (4): report the IOP as booted with SIF and SIFCMD initialised.
      if (a0 == 4) return 0x10000 | 0x20000 | 0x40000;
      return int64_t(int32_t(uint32_t(hw_regs_[0x1000F200 + (a0 & 0xFF) * 0x10])));
    }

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
  const int id = t->id;
  std::fprintf(stderr, "[kernel] CreateThread %d: entry=%08x stack=%08x+%x prio=%d\n", id, t->entry, t->stack,
               t->stack_size, t->priority);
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
    ++s.count;
  }
  (void)from_isr;
  return id;
}

// ---------------------------------------------------------------------------
// Hardware registers (placeholder until the DMAC/GS/VIF models exist)
// ---------------------------------------------------------------------------

uint64_t Kernel::mmio_read(Context&, uint32_t phys, int bytes) {
  const uint32_t reg = phys & ~7u;
  if (hw_log_count_[reg]++ < 4 && hw_log_total_++ < 2000)
    std::fprintf(stderr, "[hw] read%d  %08x -> %llx\n", bytes * 8, phys, (unsigned long long)hw_regs_[reg]);
  return hw_regs_[reg];
}

void Kernel::mmio_write(Context&, uint32_t phys, uint64_t value, int bytes) {
  const uint32_t reg = phys & ~7u;
  if (hw_log_count_[reg]++ < 4 && hw_log_total_++ < 2000)
    std::fprintf(stderr, "[hw] write%d %08x <- %llx\n", bytes * 8, phys, (unsigned long long)value);
  hw_regs_[reg] = value;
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
