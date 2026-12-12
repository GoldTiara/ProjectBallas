// SPDX-License-Identifier: GPL-3.0-or-later
#include "perf/perf_monitor.h"

#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <set>

namespace ballas::perf {

void FrameHistory::push(const FrameSample& s) {
  ring_[head_] = s;
  head_ = (head_ + 1) % kCapacity;
  count_ = std::min(count_ + 1, kCapacity);
}

FrameSummary summarize(const std::vector<float>& frame_ms) {
  FrameSummary r;
  std::vector<float> t;
  t.reserve(frame_ms.size());
  double sum = 0;
  for (float ms : frame_ms)
    if (ms > 0) t.push_back(ms), sum += ms;
  if (t.empty() || sum <= 0) return r;
  r.frames = t.size();
  r.seconds = sum / 1000.0;
  r.avg_ms = sum / double(t.size());
  r.avg_fps = 1000.0 / r.avg_ms;
  double var = 0;
  for (float ms : t) var += (ms - r.avg_ms) * (ms - r.avg_ms);
  r.stdev_ms = std::sqrt(var / double(t.size()));
  std::sort(t.begin(), t.end(), std::greater<float>());  // slowest first
  auto low = [&](size_t per) {
    const size_t n = std::max<size_t>(1, t.size() / per);
    double s = 0;
    for (size_t i = 0; i < n; ++i) s += t[i];
    return 1000.0 / (s / double(n));
  };
  r.low1_fps = low(100);
  r.low01_fps = low(1000);
  r.max_ms = t.front();
  r.min_fps = 1000.0 / r.max_ms;
  r.p99_ms = t[std::min(t.size() - 1, t.size() / 100)];
  return r;
}

FrameSummary summarize(const FrameHistory& h, double seconds) {
  std::vector<float> t;
  double sum = 0;
  for (size_t i = h.size(); i-- > 0;) {
    const float ms = h.at(i).frame_ms;
    t.push_back(ms);
    sum += std::max(0.0f, ms);
    if (seconds > 0 && sum >= seconds * 1000.0) break;
  }
  return summarize(t);
}

namespace {

std::string_view trim(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
  return s;
}

uint64_t to_u64(std::string_view s) {
  uint64_t v = 0;
  s = trim(s);
  std::from_chars(s.data(), s.data() + s.size(), v);
  return v;
}

// "123 KiB", "4 MiB", "5000" (bytes).
uint64_t to_bytes(std::string_view s) {
  s = trim(s);
  size_t i = 0;
  while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
  uint64_t v = to_u64(s.substr(0, i));
  const std::string_view unit = trim(s.substr(i));
  if (unit == "KiB") v <<= 10;
  else if (unit == "MiB") v <<= 20;
  else if (unit == "GiB") v <<= 30;
  return v;
}

bool starts_with(std::string_view s, std::string_view p) { return s.substr(0, p.size()) == p; }

bool read_file(const std::string& path, std::string& out, size_t max = 1 << 16) {
  out.clear();
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  char buf[4096];
  for (;;) {
    const ssize_t n = ::read(fd, buf, sizeof buf);
    if (n <= 0) break;
    out.append(buf, size_t(n));
    if (out.size() >= max) break;
  }
  ::close(fd);
  return true;
}

double read_number(const std::string& path, double fallback = -1) {
  std::string s;
  if (!read_file(path, s, 256) || s.empty()) return fallback;
  return std::strtod(s.c_str(), nullptr);
}

std::vector<std::string> list_dir(const std::string& path) {
  std::vector<std::string> names;
  if (DIR* d = ::opendir(path.c_str())) {
    while (dirent* e = ::readdir(d))
      if (e->d_name[0] != '.') names.emplace_back(e->d_name);
    ::closedir(d);
  }
  return names;
}

uint64_t ns_of(clockid_t clk) {
  timespec ts{};
  if (clock_gettime(clk, &ts) != 0) return 0;
  return uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);
}

}  // namespace

bool parse_fdinfo(std::string_view text, DrmClient& out) {
  out = DrmClient{};
  bool any = false;
  while (!text.empty()) {
    const size_t nl = text.find('\n');
    std::string_view line = text.substr(0, nl);
    text = nl == std::string_view::npos ? std::string_view{} : text.substr(nl + 1);
    const size_t colon = line.find(':');
    if (colon == std::string_view::npos) continue;
    const std::string_view key = trim(line.substr(0, colon)), value = trim(line.substr(colon + 1));
    if (!starts_with(key, "drm-")) continue;
    if (key == "drm-driver") {
      out.driver = value;
      any = true;
    } else if (key == "drm-pdev") {
      out.pdev = value;
    } else if (key == "drm-client-id") {
      out.client_id = to_u64(value);
      out.has_id = true;
    } else if (starts_with(key, "drm-engine-capacity-")) {
      out.engines[std::string(key.substr(20))].capacity = std::max<uint32_t>(1, uint32_t(to_u64(value)));
    } else if (starts_with(key, "drm-engine-")) {
      out.engines[std::string(key.substr(11))].busy = to_u64(value);  // "<n> ns"
    } else if (starts_with(key, "drm-total-cycles-")) {
      out.engines[std::string(key.substr(17))].total = to_u64(value);
    } else if (starts_with(key, "drm-cycles-")) {
      out.engines[std::string(key.substr(11))].busy = to_u64(value);
    } else if (starts_with(key, "drm-resident-") || key == "drm-memory-vram" || key == "drm-memory-gtt") {
      // drm-resident-<region> (xe: vram0, i915: local0, amdgpu: vram), and
      // amdgpu's older drm-memory-<region>.
      const std::string_view region = starts_with(key, "drm-resident-") ? key.substr(13) : key.substr(11);
      if (region.find("vram") != std::string_view::npos || region.find("local") != std::string_view::npos)
        out.vram_bytes += to_bytes(value);
      else if (region.find("gtt") != std::string_view::npos)
        out.gtt_bytes += to_bytes(value);
    }
  }
  return any;
}

struct SystemSampler::Impl {
  clockid_t main_clock = CLOCK_THREAD_CPUTIME_ID;
  bool have_main_clock = false;
  long page = 4096;
  bool first = true;
  std::chrono::steady_clock::time_point last;
  uint64_t proc_ns = 0, main_ns = 0;
  uint64_t sys_busy = 0, sys_total = 0;
  std::map<int, uint64_t> thread_ns;
  // GPU engines summed over our clients: busy, and (xe) the cycle clock.
  std::map<std::string, std::pair<uint64_t, uint64_t>, std::less<>> engines;
  // Sensors, found once the GPU's PCI address is known.
  bool sensors_found = false;
  std::string temp_path, power_path, energy_path, freq_path;
  double freq_scale = 1;  // to MHz
  double energy_uj = -1;
};

SystemSampler::SystemSampler() : impl_(new Impl) {
  impl_->have_main_clock = pthread_getcpuclockid(pthread_self(), &impl_->main_clock) == 0;
  impl_->page = sysconf(_SC_PAGESIZE);
  stats_.cores = int(std::max(1L, sysconf(_SC_NPROCESSORS_ONLN)));
}

SystemSampler::~SystemSampler() { delete impl_; }

bool SystemSampler::update(double interval_s) {
  Impl& m = *impl_;
  const auto now = std::chrono::steady_clock::now();
  const double dt = std::chrono::duration<double>(now - m.last).count();
  if (!m.first && dt < interval_s) return false;
  const double dt_ns = dt * 1e9;
  SystemStats& s = stats_;
  std::string text;

  // CPU: ours, the game thread's, the machine's.
  const uint64_t proc = ns_of(CLOCK_PROCESS_CPUTIME_ID);
  const uint64_t main = m.have_main_clock ? ns_of(m.main_clock) : 0;
  uint64_t busy = 0, total = 0;
  if (read_file("/proc/stat", text, 512) && starts_with(text, "cpu ")) {
    // user nice system idle iowait irq softirq steal
    uint64_t v[8] = {};
    std::string_view rest = std::string_view(text).substr(4);
    for (uint64_t& x : v) {
      rest = trim(rest);
      size_t sp = rest.find(' ');
      x = to_u64(rest.substr(0, sp));
      if (sp == std::string_view::npos) break;
      rest = rest.substr(sp);
    }
    total = v[0] + v[1] + v[2] + v[3] + v[4] + v[5] + v[6] + v[7];
    busy = total - v[3] - v[4];
  }
  if (!m.first && dt_ns > 0) {
    s.process_cpu = double(proc - m.proc_ns) / dt_ns * 100.0;
    s.main_thread_cpu = m.have_main_clock ? double(main - m.main_ns) / dt_ns * 100.0 : -1;
    s.system_cpu = total > m.sys_total ? double(busy - m.sys_busy) / double(total - m.sys_total) * 100.0 : -1;
  }
  m.proc_ns = proc, m.main_ns = main, m.sys_busy = busy, m.sys_total = total;

  // Our threads, by time on the CPU (schedstat: nanoseconds).
  std::map<int, uint64_t> thread_ns;
  s.threads.clear();
  for (const std::string& tid : list_dir("/proc/self/task")) {
    const std::string dir = "/proc/self/task/" + tid;
    if (!read_file(dir + "/schedstat", text, 128)) continue;
    const uint64_t ns = to_u64(std::string_view(text).substr(0, text.find(' ')));
    const int id = std::atoi(tid.c_str());
    thread_ns[id] = ns;
    auto it = m.thread_ns.find(id);
    if (m.first || it == m.thread_ns.end() || dt_ns <= 0) continue;
    std::string name;
    read_file(dir + "/comm", name, 64);
    while (!name.empty() && name.back() == '\n') name.pop_back();
    const double cpu = double(ns - std::min(ns, it->second)) / dt_ns * 100.0;
    if (cpu >= 0.5) s.threads.push_back({name, cpu});
  }
  m.thread_ns = std::move(thread_ns);
  std::sort(s.threads.begin(), s.threads.end(), [](auto& a, auto& b) { return a.cpu > b.cpu; });

  // Memory.
  if (read_file("/proc/self/statm", text, 128)) {
    const size_t sp = text.find(' ');
    if (sp != std::string::npos) s.rss_bytes = to_u64(std::string_view(text).substr(sp + 1, text.find(' ', sp + 1) - sp - 1)) * uint64_t(m.page);
  }
  if (read_file("/proc/meminfo", text, 4096)) {
    std::string_view t = text;
    while (!t.empty()) {
      const size_t nl = t.find('\n');
      const std::string_view line = t.substr(0, nl);
      t = nl == std::string_view::npos ? std::string_view{} : t.substr(nl + 1);
      if (starts_with(line, "MemTotal:")) s.ram_total = to_bytes(line.substr(9));
      else if (starts_with(line, "MemAvailable:")) s.ram_available = to_bytes(line.substr(13));
    }
    // meminfo says "kB" but means KiB.
    s.ram_total <<= 10, s.ram_available <<= 10;
  }

  // GPU: every DRM device file we hold, each client counted once.
  std::set<uint64_t> seen;
  std::map<std::string, std::pair<uint64_t, uint64_t>, std::less<>> engines;
  std::map<std::string, uint32_t, std::less<>> capacity;
  std::string pdev;
  uint64_t vram = 0, gtt = 0;
  bool have_gpu = false;
  char link[256];
  for (const std::string& fd : list_dir("/proc/self/fd")) {
    const ssize_t n = ::readlink(("/proc/self/fd/" + fd).c_str(), link, sizeof link - 1);
    if (n <= 0 || !starts_with(std::string_view(link, size_t(n)), "/dev/dri/")) continue;
    DrmClient c;
    if (!read_file("/proc/self/fdinfo/" + fd, text, 8192) || !parse_fdinfo(text, c)) continue;
    if (c.has_id && !seen.insert(c.client_id).second) continue;
    have_gpu = true;
    s.gpu_driver = c.driver;
    if (pdev.empty()) pdev = c.pdev;
    vram += c.vram_bytes;
    gtt += c.gtt_bytes;
    for (const auto& [name, e] : c.engines) {
      auto& acc = engines[name];
      acc.first += e.busy;
      acc.second = std::max(acc.second, e.total);  // one clock for the whole GPU
      capacity[name] = e.capacity;
    }
  }
  s.have_vram = have_gpu;
  s.vram_bytes = vram;
  s.gtt_bytes = gtt;
  s.gpu_engines.clear();
  s.gpu_busy = -1;
  if (have_gpu && !m.first && dt_ns > 0) {
    for (const auto& [name, now_e] : engines) {
      auto it = m.engines.find(name);
      if (it == m.engines.end()) continue;
      const uint64_t db = now_e.first > it->second.first ? now_e.first - it->second.first : 0;
      double pct;
      if (now_e.second) {
        const uint64_t dc = now_e.second > it->second.second ? now_e.second - it->second.second : 0;
        if (!dc) continue;
        pct = double(db) / double(dc) * 100.0;
      } else {
        pct = double(db) / dt_ns * 100.0;
      }
      pct = std::clamp(pct / double(capacity[name]), 0.0, 100.0);
      s.gpu_engines.push_back({name, pct});
      s.gpu_busy = std::max(s.gpu_busy, pct);
    }
  }
  m.engines = std::move(engines);

  // The GPU's sensors (hwmon), found from its PCI address.
  if (!m.sensors_found && !pdev.empty()) {
    m.sensors_found = true;
    const std::string dev = "/sys/bus/pci/devices/" + pdev;
    for (const std::string& h : list_dir(dev + "/hwmon")) {
      const std::string hw = dev + "/hwmon/" + h + "/";
      std::string label;
      // Temperature: the package / edge sensor, else the first one.
      for (int i = 1; i <= 32; ++i) {
        const std::string in = hw + "temp" + std::to_string(i) + "_input";
        if (::access(in.c_str(), R_OK) != 0) continue;
        read_file(hw + "temp" + std::to_string(i) + "_label", label, 64);
        while (!label.empty() && label.back() == '\n') label.pop_back();
        if (label == "pkg" || label == "edge" || m.temp_path.empty()) m.temp_path = in;
        if (label == "pkg" || label == "edge") break;
      }
      if (::access((hw + "power1_average").c_str(), R_OK) == 0) m.power_path = hw + "power1_average";
      else if (::access((hw + "power1_input").c_str(), R_OK) == 0) m.power_path = hw + "power1_input";
      else if (::access((hw + "energy1_input").c_str(), R_OK) == 0) m.energy_path = hw + "energy1_input";
      if (::access((hw + "freq1_input").c_str(), R_OK) == 0) m.freq_path = hw + "freq1_input", m.freq_scale = 1e-6;
    }
    if (m.freq_path.empty()) {
      // xe: per GT; i915: per card.
      if (::access((dev + "/tile0/gt0/freq0/act_freq").c_str(), R_OK) == 0) {
        m.freq_path = dev + "/tile0/gt0/freq0/act_freq";
      } else {
        for (const std::string& card : list_dir(dev + "/drm"))
          if (starts_with(card, "card") && ::access((dev + "/drm/" + card + "/gt_act_freq_mhz").c_str(), R_OK) == 0)
            m.freq_path = dev + "/drm/" + card + "/gt_act_freq_mhz";
      }
    }
  }
  if (!m.temp_path.empty()) {
    const double t = read_number(m.temp_path);
    s.gpu_temp_c = t >= 0 ? t / 1000.0 : -1;
  }
  if (!m.power_path.empty()) {
    const double p = read_number(m.power_path);
    s.gpu_power_w = p >= 0 ? p / 1e6 : -1;
  } else if (!m.energy_path.empty()) {
    const double e = read_number(m.energy_path);
    if (e >= 0 && m.energy_uj >= 0 && e >= m.energy_uj && dt > 0) s.gpu_power_w = (e - m.energy_uj) / 1e6 / dt;
    m.energy_uj = e;
  }
  if (!m.freq_path.empty()) {
    const double f = read_number(m.freq_path);
    s.gpu_freq_mhz = f >= 0 ? f * m.freq_scale : -1;
  }

  s.valid = !m.first;
  m.first = false;
  m.last = now;
  return true;
}

}  // namespace ballas::perf
