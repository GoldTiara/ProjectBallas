// SPDX-License-Identifier: GPL-3.0-or-later
//
// High-level emulation of the EE kernel (the BIOS part that games call with
// `syscall`): threads, semaphores, interrupt/DMA handler registration, alarms
// and the boot-time setup calls made by crt0.
//
// Every EE thread runs on its own host fiber. The EE register file lives in a
// single Context; switching threads saves/restores the registers a real
// thread switch would (GPRs, HI/LO, SA, FPU) and swaps fibers. Switches only
// happen inside syscalls, so generated code never sees one mid-function.
//
// Interrupts (VBLANK, alarms) are delivered at syscalls and while every thread
// is waiting. Handlers run on the current fiber with their own register frame
// and stack, like the kernel's interrupt dispatcher.
#pragma once
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "ee/sif.h"
#include "gs/gif.h"
#include "gs/gs.h"
#include "host/fiber.h"
#include "runtime/context.h"
#include "vu/vif.h"
#include "vu/vu_micro.h"

namespace ballas::ee {

// Registers saved across a thread switch.
struct ThreadRegs {
  Reg128 gpr[32];
  Reg128 hi, lo;
  uint32_t sa = 0;
  uint32_t fpr[32] = {};
  uint32_t facc = 0, fcr31 = 0;
  uint32_t status = 0;  // COP0 Status (EI/DI are per thread)
};

enum class ThreadState { Dormant, Ready, Waiting, Suspended, WaitSuspended };
enum class WaitKind { None, Sleep, Sema };

struct Thread {
  int id = 0;
  uint32_t entry = 0, stack = 0, stack_size = 0, gp = 0;
  int init_priority = 0, priority = 0;
  ThreadState state = ThreadState::Dormant;
  WaitKind wait = WaitKind::None;
  int wait_id = 0;
  int wakeup_count = 0;
  uint64_t ready_seq = 0;  // FIFO order among threads of equal priority
  ThreadRegs regs;
  std::unique_ptr<host::Fiber> fiber;
  bool started_fiber = false;
  // The thread function is an empty busy loop (a game's idle thread). It is
  // never scheduled: when nothing else can run, the kernel skips time instead.
  bool spins = false;
};

struct Semaphore {
  int id = 0;
  int count = 0, max_count = 0, init_count = 0;
  uint32_t attr = 0, option = 0;
  std::vector<int> waiters;  // thread ids, FIFO
};

struct Handler {
  int id = 0;
  int cause = 0;  // INTC cause or DMAC channel
  uint32_t func = 0, arg = 0, gp = 0;
  bool enabled = true;
};

// One of the four EE timers (T0-T3). The count is derived from the cycle
// clock: count = base_count + (now - base_cycle) / divider, kept unwrapped so
// compare/overflow events between two polls can be found exactly.
struct EeTimer {
  uint32_t mode = 0, comp = 0, hold = 0;
  uint64_t base_cycle = 0;
  int64_t base_count = 0;
  int64_t checked = 0;  // unwrapped count up to which events were found
  bool pending = false;  // interrupt latched, not delivered yet
};

struct Alarm {
  int id = 0;
  uint64_t due_hsync = 0;
  uint16_t time = 0;
  uint32_t func = 0, arg = 0, gp = 0;
};

class Kernel : public Hooks {
 public:
  explicit Kernel(Context& c);
  ~Kernel() override;

  // Runs the program from its ELF entry point until it exits.
  // boot_path is passed to main() as argv[0].
  int run(uint32_t entry, const std::string& boot_path);

  // Hooks.
  void syscall(Context& c, uint32_t pc) override;
  uint64_t mmio_read(Context& c, uint32_t phys, int bytes) override;
  void mmio_write(Context& c, uint32_t phys, uint64_t value, int bytes) override;
  void breakpoint(Context& c, uint32_t pc, uint32_t code) override;
  void poll(Context& c) override;
  void vu0_callms(Context& c, uint32_t addr) override;

  // Statistics shown at exit.
  struct Stats {
    uint64_t syscalls = 0, switches = 0, vblanks = 0, interrupts = 0, dma_transfers = 0;
  };
  const Stats& stats() const { return stats_; }
  // Host time spent sleeping in real-time mode while the game waited for the
  // PS2 clock (the headroom the performance overlay shows), in ns.
  uint64_t idle_sleep_ns() const { return idle_sleep_ns_; }

  // Verbose syscall logging.
  bool trace_syscalls = false;

  Sif& sif() { return sif_; }

  // Prints every thread's state (for diagnosing hangs).
  void dump_threads() const;

  // Real time: the guest clock follows the host clock, GS and VU1 work
  // included. The game then runs at its real speed and drops frames when
  // emulation cannot keep up, instead of slowing down.
  void set_realtime(bool on) {
    exclude_gs_time_ = !on;
    realtime_ = on;
  }
  // Deterministic: the guest clock counts executed work instead of host
  // time, so a run with the same input repeats exactly (for debugging).
  void set_deterministic(bool on) { deterministic_ = on; }

  // Writes the displayed frame as a PPM image into `dir` every `every` vblanks,
  // from vblank `from` on.
  void set_frame_dump(std::string dir, int every, uint64_t from = 0) {
    frame_dir_ = std::move(dir);
    frame_every_ = every;
    frame_from_ = from;
  }
  gs::Gs& gs() { return gs_; }

  // Called with the displayed frame every `every` vblanks; returning false
  // ends the program (the window was closed).
  void set_frame_sink(std::function<bool(const uint32_t*, int, int)> sink, int every) {
    frame_sink_ = std::move(sink);
    sink_every_ = every;
  }
  // Tried first at the same vblanks when set: the displayed frame left on the
  // GS backend's GPU (Gs::display_on_device), for a window on that device.
  // Returns 1 once shown, 0 to end the program, and -1 for the frame
  // sink's copy in host memory instead.
  void set_device_frame_sink(std::function<int(uint64_t buffer, int width, int height)> sink) {
    device_sink_ = std::move(sink);
  }

  // Called when the game starts a DMA transfer, before it runs: channel,
  // CHCR as written, and the channel's MADR, QWC and TADR (for tracing).
  void set_dma_observer(std::function<void(int, uint32_t, uint32_t, uint32_t, uint32_t)> observer) {
    dma_observer_ = std::move(observer);
  }

  // Called before each DMA tag of a VIF1 source chain is processed, with the
  // tag's address: everything before it has reached VIF1 (and the GS). It
  // returns an address it wants to see within the data still to come (or 0):
  // when a tag's data runs over that address, the observer is called again
  // with it, once everything before it has been sent.
  void set_vif1_tag_observer(std::function<uint32_t(uint32_t)> observer) { vif1_tag_observer_ = std::move(observer); }

  // Called for each run of quadwords DMA copies from the scratchpad to main
  // memory: scratchpad offset, destination address, quadword count.
  void set_spr_copy_observer(std::function<void(uint32_t, uint32_t, uint32_t)> observer) {
    spr_copy_observer_ = std::move(observer);
  }

  // Called at the start of every vblank, before its interrupts (input).
  void set_vblank_hook(std::function<void()> hook) { vblank_hook_ = std::move(hook); }

  // Guest time in milliseconds (EE clock, without host time spent in the GS).
  uint64_t guest_ms() const { return now_cycles() / 147456; }

 private:
  // Scheduling.
  Thread* current() { return threads_.at(current_).get(); }
  void save_regs(ThreadRegs& r);
  void load_regs(const ThreadRegs& r);
  void make_ready(Thread& t);
  void reschedule();  // may switch fibers
  void block_current(WaitKind kind, int id);
  Thread* pick_next();
  void switch_to(Thread& next);
  void thread_main(int id);

  // Time and interrupts.
  void poll_events(bool idle);
  bool interrupts_enabled() const;
  void deliver_pending();
  void raise_intc(int cause);
  void raise_dmac(int channel);
  void run_handler(uint32_t func, uint32_t gp, uint32_t a0, uint32_t a1, uint32_t a2);
  uint64_t now_hsync() const;
  uint64_t now_cycles() const;  // EE bus clock (147.456 MHz)

  // EE timers.
  int64_t timer_ticks(const EeTimer& t, uint64_t now) const;  // unwrapped
  uint32_t timer_count(const EeTimer& t, uint64_t now) const;
  void timer_rebase(EeTimer& t, uint64_t now, uint32_t count);
  void update_timer(EeTimer& t, uint64_t now);  // finds events, latches the interrupt
  void poll_timers(uint64_t now);
  uint64_t next_timer_event(uint64_t now) const;  // in cycles, UINT64_MAX if none
  uint64_t timer_read(uint32_t reg);
  void timer_write(uint32_t reg, uint32_t value);

  // VIF1 FIFO: only VIFcodes are decoded (payloads skipped) to track
  // MSKPATH3, which games wait on through GIF_STAT.M3P.
  void vif1_fifo_word(uint32_t w);
  uint32_t gif_stat();

  // Walks a DMA transfer (normal or source chain) and hands the data to
  // sink(words, count): whole quadwords, or tag halves when TTE is set. Returns the number of quadwords moved.
  template <typename Sink>
  uint64_t dma_walk(uint32_t base, uint32_t chcr, Sink sink, bool whole_tag = false);
  void dma_spr(int ch, uint32_t base, uint32_t chcr);  // scratchpad channels 8/9
  uint32_t dma_qword_addr(uint32_t addr) const;

  // Syscalls.
  int64_t dispatch(int num, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t t0);
  int create_thread(uint32_t param);
  int start_thread(int id, uint32_t arg);
  void exit_thread();
  [[noreturn]] void request_exit(int code);
  int sleep_thread();
  int wakeup_thread(int id, bool from_isr);
  int wait_sema(int id);
  int signal_sema(int id, bool from_isr);

  Context& c_;
  Stats stats_;
  Sif sif_;

  std::map<int, std::unique_ptr<Thread>> threads_;
  std::vector<std::unique_ptr<host::Fiber>> dead_fibers_;
  std::unique_ptr<host::Fiber> home_;
  int current_ = 0;
  int next_thread_id_ = 1;
  uint64_t ready_seq_ = 0;
  bool in_interrupt_ = false;
  bool need_resched_ = false;
  int exit_code_ = 0;
  bool exited_ = false;

  std::map<int, Semaphore> semas_;
  int next_sema_id_ = 1;

  std::vector<Handler> intc_handlers_, dmac_handlers_;
  int next_handler_id_ = 1;
  uint32_t intc_mask_ = 0, dmac_mask_ = 0;

  EeTimer timers_[4];

  gs::Gs gs_;
  gs::Gif gif_{gs_};

  // VU1 (micro mode only) and the VIFs feeding both VUs.
  alignas(16) uint8_t vu1_mem_[16384] = {};
  alignas(16) uint8_t vu1_micro_[16384] = {};
  uint32_t vu1_micro_gen_ = 0;  // changes whenever vu1_micro_ does
  vu::VuRegs vu1_regs_;
  uint32_t vu1_tpc_ = 0;
  uint64_t vu1_programs_ = 0;
  void vu1_run(uint32_t start);
  vu::Vif vif0_{vif_config(0)};
  vu::Vif vif1_{vif_config(1)};
  vu::Vif::Config vif_config(int unit);
  std::string frame_dir_;
  int frame_every_ = 0;
  uint64_t frame_from_ = 0;
  uint64_t frames_dumped_ = 0;
  std::function<bool(const uint32_t*, int, int)> frame_sink_;
  std::function<int(uint64_t, int, int)> device_sink_;
  std::function<void()> vblank_hook_;
  std::function<void(int, uint32_t, uint32_t, uint32_t, uint32_t)> dma_observer_;
  std::function<uint32_t(uint32_t)> vif1_tag_observer_;
  std::function<void(uint32_t, uint32_t, uint32_t)> spr_copy_observer_;
  int sink_every_ = 1;
  bool quit_requested_ = false;
  std::vector<uint32_t> frame_rgba_;
  void dump_frame();
  void gs_events();

  bool path3_vif_mask_ = false;   // MSKPATH3
  // PATH3 (GIF DMA) data waiting for the GIF. A transfer started while VIF1
  // masks PATH3 is queued; each time VIF1 opens the mask, PATH3 sends at
  // least up to the end of its current EOP packet (the mask takes effect
  // between packets), and FLUSHA with the mask open sends the rest. The
  // channel stays busy until the queue drains. Games interleave texture
  // uploads with drawing this way.
  std::vector<uint32_t> path3_queue_;
  size_t path3_pos_ = 0;
  uint32_t path3_base_ = 0;       // channel register base, while busy
  bool path3_window_ = false;     // the mask was opened since PATH3 last ran
  void path3_pump(bool to_eop);
  void path3_mask(bool masked);
  void path3_done();
  uint32_t gif_mode_ = 0;         // GIF_MODE (M3R in bit 0)
  // GIF transfers complete instantly, but some code waits for the FIFO to
  // fill after starting one: GIF_STAT reports data for a few reads.
  uint32_t gif_fifo_reads_ = 0;
  // DMAC completions raised while a handler runs (handlers chain transfers),
  // delivered once it returns.
  uint32_t dmac_pending_ = 0;
  uint32_t intc_pending_ = 0;
  // The clock stops while a handler runs: handlers are far slower here than
  // on hardware, and they program compare values only a few ticks ahead.
  uint64_t handler_cycles_ = 0;

  std::map<int, Alarm> alarms_;
  int next_alarm_id_ = 1;

  std::string boot_path_;
  uint32_t heap_end_ = 0;
  uint32_t vsync_flag_ptr_ = 0, vsync_csr_ptr_ = 0;
  uint64_t gs_imr_ = 0xFF00;
  // GS CSR: FINISH (bit 1) and VSINT (bit 3) flags, FIELD (bit 13), and the
  // revision/id in bits 16-31.
  uint64_t gs_csr_ = 0x551B0000;

  std::chrono::steady_clock::time_point start_time_;
  // Host time spent emulating the GS (drawing, presenting frames). On a PS2
  // the GS works in parallel with the EE, so this time is taken out of the
  // guest clock; otherwise slow drawing would make vblanks outrun the game.
  std::chrono::steady_clock::duration gs_time_{};
  bool exclude_gs_time_ = true;  // false in real-time mode (set_realtime)
  bool realtime_ = false;        // idle time is waited for, not skipped
  bool deterministic_ = false;
  uint64_t virt_cycles_ = 0;     // deterministic clock
  // Nested scopes count once: only the outermost one adds its time.
  struct GsClock {
    explicit GsClock(Kernel& k) : k_(k), t0_(std::chrono::steady_clock::now()) { ++k_.gs_clock_depth_; }
    ~GsClock() {
      if (--k_.gs_clock_depth_ == 0 && k_.exclude_gs_time_) k_.gs_time_ += std::chrono::steady_clock::now() - t0_;
    }
    Kernel& k_;
    std::chrono::steady_clock::time_point t0_;
  };
  int gs_clock_depth_ = 0;
  uint64_t next_vblank_ = 0;  // in hsync units
  uint64_t idle_sleep_ns_ = 0;
  uint64_t idle_hsync_ = 0;   // time skipped while idle (fast-forward)
  // VU1 work done by the last vblank, and the last vblank after which the
  // game had drawn something in 3D: real-time runs only wait while it does.
  uint64_t vu1_at_vblank_ = 0, last_drawn_vblank_ = 0;

  // Simple register file for hardware registers not modelled yet.
  std::map<uint32_t, uint64_t> hw_regs_;
  std::map<uint32_t, uint32_t> hw_log_count_;
  uint32_t hw_log_total_ = 0;
};

}  // namespace ballas::ee
