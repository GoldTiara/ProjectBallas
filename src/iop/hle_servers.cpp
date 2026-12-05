// SPDX-License-Identifier: GPL-3.0-or-later
#include "iop/hle_servers.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>

#include "runtime/memory.h"

namespace ballas::iop {

namespace {

using Call = ee::Sif::Call;
using Bytes = std::vector<uint8_t>;

uint32_t arg32(const Call& c, size_t i) {
  uint32_t v = 0;
  if ((i + 1) * 4 <= c.data.size()) std::memcpy(&v, c.data.data() + i * 4, 4);
  return v;
}
void set_arg32(Call& c, size_t i, uint32_t v) {
  if ((i + 1) * 4 <= c.data.size()) std::memcpy(c.data.data() + i * 4, &v, 4);
}
std::string arg_str(const Call& c, size_t offset, size_t max) {
  std::string s;
  for (size_t i = offset; i < c.data.size() && i < offset + max && c.data[i]; ++i) s += char(c.data[i]);
  return s;
}
Bytes words(std::initializer_list<uint32_t> w) {
  Bytes b(w.size() * 4);
  std::memcpy(b.data(), std::data(w), b.size());
  return b;
}
uint8_t bcd(int v) { return uint8_t(((v / 10) << 4) | (v % 10)); }

constexpr uint32_t kSector = 2048;
constexpr uint32_t kDiskTypeDvdPs2 = 0x14;
constexpr uint32_t kStatusPaused = 0x0A;

struct CdState {
  const iso::Image* disc;
  ee::Sif* sif;
  uint32_t stream_pos = 0;
  uint32_t stream_buffer = 0;
  bool streaming = false;
  uint64_t sectors_read = 0;
  bool trace = false;

  void read_to_ee(uint32_t lsn, uint32_t count, uint32_t dest) {
    std::vector<uint8_t> buf(size_t(count) * kSector);
    if (!disc->read_sectors(lsn, count, buf)) {
      std::fprintf(stderr, "[cdvd] read of %u sectors at %u failed\n", count, lsn);
      return;
    }
    Context& c = sif->ee();
    for (size_t i = 0; i < buf.size(); ++i) mem::write<uint8_t>(c, dest + uint32_t(i), buf[i]);
    sectors_read += count;
  }
  void read_to_iop(uint32_t lsn, uint32_t count, uint32_t dest) {
    std::vector<uint8_t> buf(size_t(count) * kSector);
    if (!disc->read_sectors(lsn, count, buf)) return;
    auto& ram = sif->iop_ram();
    for (size_t i = 0; i < buf.size(); ++i) ram[(dest + i) & (ram.size() - 1)] = buf[i];
    sectors_read += count;
  }
};

// Streamed track (radio, cutscene audio) of the game's audio driver. The
// table exchanged by "game audio 2" fn 1 has a 0xC4-byte stream section at
// 0xA04. Request fields written by the EE:
//   +0xAC track id (-1: none/stop)   +0xB8 start offset (ms, >= 0 to load)
// State fields the driver writes back:
//   +0xAC current track   +0xB4 current track again   +0xB8 status or position
//   +0xBC length (ms)     +0xC0 paused flag (byte)
// Status values: -6 idle, -1 loading, -2 loaded (waiting to play), -3
// playing (the field then holds the play position in ms instead), -4 ending.
// Playback starts when the EE keys on a voice of bank 0 (the stream bank).
// No audio is produced: the position just follows the guest clock.
class AudioTrack {
 public:
  void exchange(std::vector<uint8_t>& t, uint64_t now_ms) {
    if (t.size() < kStream + 0xC4) return;
    const int32_t req = get(t, kStream + 0xAC), offset = get(t, kStream + 0xB8);
    switch (status_) {
      case kIdle:
        if (req >= 0 && offset >= 0) { status_ = kLoading; current_ = req; }
        break;
      case kLoading:
        status_ = req == -1 ? kIdle : kLoaded;
        break;
      case kLoaded:
        if (req == -1) status_ = kIdle;
        else if (stream_voice_started(t)) { status_ = kPlaying; start_ms_ = now_ms; }
        break;
      default:  // playing
        if (req == -1) status_ = kIdle;
        break;
    }
    if (status_ == kIdle) current_ = -1;
    set(t, kStream + 0xAC, current_);
    set(t, kStream + 0xB4, current_);
    set(t, kStream + 0xB8, status_ == kPlaying ? int32_t(std::min<uint64_t>(now_ms - start_ms_, 0x7FFFFFFF)) : status_);
    set(t, kStream + 0xBC, status_ == kPlaying ? kLengthMs : 0);
    t[kStream + 0xC0] = 0;
  }

 private:
  static constexpr size_t kStream = 0xA04, kVoices = 0x414;
  static constexpr int32_t kIdle = -6, kLoading = -1, kLoaded = -2, kPlaying = -3;
  static constexpr int32_t kLengthMs = 10 * 60 * 1000;  // unknown without decoding the track

  // The voice section holds 48 voices: int16 status at +0x180 (>= 0: key
  // on), bank at +0x1E0 and sound at +0x240.
  static bool stream_voice_started(const std::vector<uint8_t>& t) {
    for (size_t v = 0; v < 48; ++v) {
      const int16_t status = get16(t, kVoices + 0x180 + v * 2), bank = get16(t, kVoices + 0x1E0 + v * 2);
      if (status >= 0 && bank == 0) return true;
    }
    return false;
  }
  static int16_t get16(const std::vector<uint8_t>& t, size_t o) {
    int16_t v;
    std::memcpy(&v, &t[o], 2);
    return v;
  }
  static int32_t get(const std::vector<uint8_t>& t, size_t o) {
    int32_t v;
    std::memcpy(&v, &t[o], 4);
    return v;
  }
  static void set(std::vector<uint8_t>& t, size_t o, int32_t v) { std::memcpy(&t[o], &v, 4); }

  int32_t status_ = kIdle, current_ = -1;
  uint64_t start_ms_ = 0;
};

}  // namespace

void install_hle_servers(ee::Sif& sif, const iso::Image& disc, std::function<uint64_t()> clock) {
  auto cd = std::make_shared<CdState>();
  cd->disc = &disc;
  cd->sif = &sif;

  // CDVDFSV: initialisation.
  sif.add_server(0x80000592, "cdvdfsv init", [](Call& c) {
    Bytes r(c.recv_size, 0);
    if (r.size() >= 16) r[12] = 0xFF;
    return r;
  });

  // CDVDFSV: S-commands (status and configuration).
  sif.add_server(0x80000593, "cdvdfsv scmd", [cd](Call& c) -> Bytes {
    switch (c.function) {
      case 0x01: {  // ReadClock: result, then sceCdCLOCK {stat, second, minute, hour, pad, day, month, year} in BCD
        const std::time_t t = std::time(nullptr);
        std::tm tm{};
        localtime_r(&t, &tm);
        Bytes r = words({1, 0, 0});
        const uint8_t clk[8] = {0, bcd(tm.tm_sec), bcd(tm.tm_min), bcd(tm.tm_hour), 0, bcd(tm.tm_mday),
                                bcd(tm.tm_mon + 1), bcd(tm.tm_year % 100)};
        std::memcpy(r.data() + 4, clk, 8);
        return r;
      }
      case 0x03: return words({kDiskTypeDvdPs2});  // GetDiskType
      case 0x04: return words({0});                // GetError
      case 0x05: return words({1, 0});             // TrayReq: tray closed, no change
      case 0x0C: return words({kStatusPaused});    // Status
      case 0x16: return words({1});                // Break
      case 0x22: return words({1});                // SetMediaMode
      case 0x27: return words({1, 0, 0});          // ReadDvdDualInfo: single layer
      default:
        std::fprintf(stderr, "[cdvd] S-command 0x%02x not implemented, returning success\n", c.function);
        return words({1});
    }
  });

  // CDVDFSV: N-commands (reads, streaming, drive control).
  sif.add_server(0x80000595, "cdvdfsv ncmd", [cd](Call& c) -> Bytes {
    switch (c.function) {
      case 0x01: case 0x03: {  // Read / DvdRead(lsn, count, dest, mode)
        const uint32_t lsn = arg32(c, 0), count = arg32(c, 1), dest = mem::phys_addr(arg32(c, 2));
        if (cd->trace) std::fprintf(stderr, "[cdvd] read lsn %u count %u -> %08x\n", lsn, count, dest);
        cd->read_to_ee(lsn, count, dest);
        return words({0});
      }
      case 0x0C: case 0x0D: {  // ReadIopMem
        cd->read_to_iop(arg32(c, 0), arg32(c, 1), arg32(c, 2) & 0x1FFFFF);
        return words({0});
      }
      case 0x0F: {  // ReadChain: up to 64 (lsn, count, dest) tuples ending with ~0
        for (size_t i = 0; i < 64; ++i) {
          const uint32_t lsn = arg32(c, i * 3), count = arg32(c, i * 3 + 1), dest = arg32(c, i * 3 + 2);
          if (lsn == ~0u || count == ~0u || dest == ~0u) break;
          if (dest & 1) cd->read_to_ee(lsn, count, dest & 0x1FFFFFFE);
          else cd->read_to_iop(lsn, count, dest & 0x1FFFFF);
        }
        return {};
      }
      case 0x04: return words({1});  // GetToc
      case 0x05: case 0x06: case 0x07: case 0x08: return words({1});  // Seek, Standby, Stop, Pause
      case 0x09: {  // Stream(sector, count, dest, cmd, mode)
        const uint32_t sector = arg32(c, 0), count = arg32(c, 1), dest = arg32(c, 2), cmd = arg32(c, 3);
        switch (cmd) {
          case 1: cd->stream_pos = sector; cd->streaming = true; return words({1});   // start
          case 2:                                                                        // read
            cd->read_to_ee(cd->stream_pos, count, mem::phys_addr(dest));
            cd->stream_pos += count;
            return words({count});
          case 3: cd->streaming = false; return words({1});        // stop
          case 4: case 9: cd->stream_pos = sector; return words({1});  // seek
          case 5: cd->stream_buffer = sector; return words({1});    // init
          case 6: return words({cd->stream_buffer});                // status
          default:
            std::fprintf(stderr, "[cdvd] stream command %u not implemented\n", cmd);
            return words({1});
        }
      }
      case 0x0E: return words({2});  // DiskReady: ready
      default:
        std::fprintf(stderr, "[cdvd] N-command 0x%02x not implemented, returning success\n", c.function);
        return words({1});
    }
  });

  sif.add_server(0x80000596, "cdvdfsv poweroff", [](Call&) { return Bytes{}; });

  // CDVDFSV: file search. sceCdlFILE {lsn, size, name[16], date[8]} followed by the path.
  sif.add_server(0x80000597, "cdvdfsv search", [cd](Call& c) -> Bytes {
    const size_t path_offset = c.data.size() == 0x124 ? 0x20 : 0x24;
    std::string path = arg_str(c, path_offset, 256);
    const auto e = cd->disc->find(path);
    if (!e || e->is_dir) {
      std::fprintf(stderr, "[cdvd] search \"%s\": not found\n", path.c_str());
      return words({0});
    }
    set_arg32(c, 0, e->lba);
    set_arg32(c, 1, e->size);
    for (size_t i = 0; i < 16 && 8 + i < c.data.size(); ++i) c.data[8 + i] = i < e->name.size() ? uint8_t(e->name[i]) : 0;
    if (cd->trace) std::fprintf(stderr, "[cdvd] search \"%s\": lsn %u size %u\n", path.c_str(), e->lba, e->size);
    return words({1});
  });

  auto disk_ready = [](Call&) { return words({2}); };
  sif.add_server(0x8000059A, "cdvdfsv diskready", disk_ready);
  sif.add_server(0x8000059C, "cdvdfsv diskready", disk_ready);

  // LOADFILE: module loading. Modules are replaced by these HLE servers, so
  // loading only reports success with a fresh module id.
  auto next_module = std::make_shared<int>(1);
  sif.add_server(0x80000006, "loadfile", [next_module](Call& c) -> Bytes {
    if (c.function == 0xFF) return Bytes{'3', '0', '0', '0'};  // library version, checked by the EE side
    // Load requests carry the module path; report it and succeed.
    std::string path;
    for (size_t off : {size_t(8), size_t(4), size_t(0)}) {
      path = arg_str(c, off, 252);
      if (path.find(':') != std::string::npos) break;
    }
    std::fprintf(stderr, "[iop] load module %s (fn %u) -> id %d (HLE)\n", path.c_str(), c.function, *next_module);
    return words({uint32_t((*next_module)++), 0});
  });

  // PADMAN: controller ports. The pad buffers live in EE memory; libpad
  // reads the state the IOP writes there. No input source is connected yet,
  // so the pads report "connected, no buttons pressed, sticks centred".
  auto pad = [](Call& c) -> Bytes {
    Bytes r(std::max<uint32_t>(c.recv_size, 32), 0);
    auto ret = [&](size_t i, uint32_t v) { if ((i + 1) * 4 <= r.size()) std::memcpy(r.data() + i * 4, &v, 4); };
    Context& ee = *reinterpret_cast<Context*>(c.user);
    const uint32_t sub = arg32(c, 0);
    switch (sub) {
      case 0x01: case 0x80000100: {  // open(port, slot, buffer)
        const uint32_t port = arg32(c, 1), slot = arg32(c, 2), buf = arg32(c, 4);
        std::fprintf(stderr, "[pad] open port %u slot %u buffer %08x\n", port, slot, buf);
        auto b8 = [&](uint32_t off, uint8_t v) { mem::write<uint8_t>(ee, buf + off, v); };
        auto b32 = [&](uint32_t off, uint32_t v) { mem::write<uint32_t>(ee, buf + off, v); };
        const bool ex = mem::read<uint8_t>(ee, buf) == 0xFF && mem::read<uint8_t>(ee, buf + 0x80) == 0xFF;
        if (ex) {
          const uint8_t data[8] = {0, 0x73, 0xFF, 0xFF, 0x7F, 0x7F, 0x7F, 0x7F};
          for (uint32_t i = 0; i < 32; ++i) b8(i, i < 8 ? data[i] : 0);
          b32(0x58, 0); b32(0x60, 32); b8(0x64, 1); b8(0x65, 0x70); b8(0x68, 4); b8(0x69, 0);
          mem::write<uint16_t>(ee, buf + 0x50, 7);
          b8(0x70, 6); b8(0x71, 0); b8(0x72, 1);
        } else {
          const uint32_t frame_size = mem::read<uint8_t>(ee, buf + 0x88) == 0xFF ? 0x80 : 0x40;
          for (uint32_t f = 0; f < 2; ++f) {
            const uint32_t base = f * frame_size;
            b32(base + 0x00, f);
            b8(base + 0x04, 6); b8(base + 0x05, 0); b8(base + 0x06, 1);
            const uint8_t data[8] = {0, 0x73, 0xFF, 0xFF, 0x7F, 0x7F, 0x7F, 0x7F};
            for (uint32_t i = 0; i < 32; ++i) b8(base + 0x08 + i, i < 8 ? data[i] : 0);
            b32(base + 0x28, 32);
          }
        }
        ret(3, 1);
        break;
      }
      case 0x12: ret(3, 0x400); break;  // module version 4.0
      case 0x10: ret(3, 1); break;      // init
      case 0x08: ret(5, 1); break;      // set actuator align
      case 0x80000105: case 0x8000010D: ret(3, 1); break;  // set main mode, close
      default:
        std::fprintf(stderr, "[pad] command 0x%08x not implemented, returning success\n", sub);
        ret(3, 1);
        break;
    }
    return r;
  };
  for (uint32_t sid : {0x80000100u, 0x80000101u, 0x8000010Fu, 0x8000011Fu}) sif.add_server(sid, "padman", pad);

  // FILEIO (2.2+ protocol): each request carries a header {semaphore, result
  // pointer, result size}. The IOP writes a reply record to the EE buffer
  // registered by function 0xFF and sends SIFCMD 0x80000011; the EE handler
  // then stores the result and signals the semaphore.
  struct OpenFile { iso::Entry entry; uint32_t pos = 0; };
  struct FileIo {
    uint32_t reply_buffer = 0;
    std::map<int, OpenFile> files;
    int next_fd = 1;
  };
  auto fio = std::make_shared<FileIo>();
  sif.add_server(0x80000001, "fileio", [fio, cd](Call& c) -> Bytes {
    Context& ee = *reinterpret_cast<Context*>(c.user);
    if (c.function == 0xFF) {
      fio->reply_buffer = arg32(c, 0);
      Bytes r = {'3', '0', '0', '0', '.', '.', '.', '.'};  // version string checked by the EE library
      r.resize(c.recv_size);
      return r;
    }
    const uint32_t sema = arg32(c, 0), result_ptr = arg32(c, 1), result_size = arg32(c, 2);
    int32_t result = 0;
    std::vector<uint32_t> extra;  // reply words after the result
    switch (c.function) {
      case 0: {  // open(flags, ?, name)
        const std::string name = arg_str(c, 20, 1024);
        const auto e = name.rfind("cdrom", 0) == 0 ? cd->disc->find(name) : std::nullopt;
        if (!e || e->is_dir) {
          result = -2;  // ENOENT
          std::fprintf(stderr, "[fileio] open \"%s\" failed\n", name.c_str());
        } else {
          result = fio->next_fd++;
          fio->files[result] = OpenFile{*e, 0};
          if (cd->trace) std::fprintf(stderr, "[fileio] open \"%s\" -> fd %d\n", name.c_str(), result);
        }
        break;
      }
      case 1:  // close(fd)
        result = fio->files.erase(int(arg32(c, 3))) ? 0 : -9;
        break;
      case 2: {  // read(fd, buffer, size)
        auto it = fio->files.find(int(arg32(c, 3)));
        if (it == fio->files.end()) { result = -9; break; }
        OpenFile& f = it->second;
        const uint32_t buffer = arg32(c, 4), size = arg32(c, 5);
        const uint32_t n = f.pos >= f.entry.size ? 0 : std::min(size, f.entry.size - f.pos);
        std::vector<uint8_t> data(n);
        if (n && !cd->disc->read(f.entry, f.pos, data)) { result = -5; break; }
        for (uint32_t i = 0; i < n; ++i) mem::write<uint8_t>(ee, buffer + i, data[i]);
        f.pos += n;
        result = int32_t(n);
        break;
      }
      case 4: {  // lseek(fd, offset, whence)
        auto it = fio->files.find(int(arg32(c, 3)));
        if (it == fio->files.end()) { result = -9; break; }
        OpenFile& f = it->second;
        const int32_t off = int32_t(arg32(c, 4));
        const uint32_t whence = arg32(c, 5);
        const int64_t base = whence == 0 ? 0 : whence == 1 ? int64_t(f.pos) : int64_t(f.entry.size);
        f.pos = uint32_t(std::max<int64_t>(0, base + off));
        result = int32_t(f.pos);
        break;
      }
      case 12: {  // getstat(stat buffer, name)
        const uint32_t stat_buf = arg32(c, 3);
        const std::string name = arg_str(c, 16, 1024);
        const auto e = cd->disc->find(name);
        if (!e) { result = -2; break; }
        // iox_stat_t { mode, attr, size, ctime[8], atime[8], mtime[8], hisize, private[6] }
        uint32_t st[16] = {};
        st[0] = e->is_dir ? 0x1027 : 0x2017;  // directory / regular file, readable
        st[2] = e->size;
        for (int i = 0; i < 16; ++i) mem::write<uint32_t>(ee, stat_buf + uint32_t(i) * 4, st[i]);
        extra.push_back(stat_buf);
        extra.insert(extra.end(), std::begin(st), std::end(st));
        break;
      }
      case 9: result = -2; break;  // dopen: no directory listing yet
      default:
        std::fprintf(stderr, "[fileio] function %u not implemented, returning 0\n", c.function);
        break;
    }
    if (fio->reply_buffer) {
      std::vector<uint32_t> reply = {sema, c.function, result_ptr, result_size, uint32_t(result)};
      reply.insert(reply.end(), extra.begin(), extra.end());
      while (reply.size() < 8) reply.push_back(0);
      for (size_t i = 0; i < reply.size(); ++i) mem::write<uint32_t>(ee, fio->reply_buffer + uint32_t(i) * 4, reply[i]);
      cd->sif->send_command(0x80000011, {});
    }
    return words({1});
  });

  // MCSERV (memory cards). Only the version handshake for now; every other
  // request reports "no card" until memory cards are emulated.
  sif.add_server(0x80000400, "mcserv", [](Call& c) -> Bytes {
    if (c.function == 0xFE) return words({0, 0x216, 0x238});  // result, mcserv and mcman versions (v2.16 / v2.38)
    static std::set<uint32_t> logged;
    if (logged.insert(c.function).second)
      std::fprintf(stderr, "[mc] function 0x%x not implemented (no memory card)\n", c.function);
    return words({uint32_t(-1), 0, 0, 0});
  });

  // Sound drivers. Audio is not emulated yet: calls succeed with zeroed
  // replies (0 is "done/ok" for the status queries the game polls).
  auto silent = [](const char* name) {
    return [name](Call& c) -> Bytes {
      static std::set<std::pair<const char*, uint32_t>> logged;
      if (logged.insert({name, c.function}).second)
        std::fprintf(stderr, "[audio] %s function 0x%x ignored (no audio yet)\n", name, c.function);
      return Bytes(std::max<size_t>(c.recv_size, 16), 0);
    };
  };
  sif.add_server(0x80000701, "sdrdrv", silent("sdrdrv"));
  // Second server of the game's audio driver (IOPAUDIO.IRX). fn 0 is its
  // init and must report success (nonzero). fn 1 is the per-frame exchange:
  // the EE sends its request table and gets the driver's state back in the
  // same layout. Most of it is echoed, so every requested sound is
  // "accepted"; the streamed track needs a model of the driver's state
  // machine, because the game waits on it (see AudioTrack).
  auto track = std::make_shared<AudioTrack>();
  sif.add_server(0x65686580, "game audio 2", [track, clock, other = silent("game audio 2")](Call& c) -> Bytes {
    if (c.function == 0) return words({1, 0, 0, 0});
    if (c.function == 1) {
      Bytes r = c.data;
      track->exchange(r, clock ? clock() : 0);
      return r;
    }
    return other(c);
  });
  // The game's own IOP audio driver also streams disc data for the EE.
  //   fn 1 (channel, ee_dest, lsn, sectors): start a read; nonzero = accepted
  //   fn 2 (channel): last error, 0 = none
  //   fn 3 (channel): busy, 0 = idle
  // Reads complete immediately. Everything else is ignored until audio exists.
  sif.add_server(0x65686577, "game audio", [cd, other = silent("game audio")](Call& c) -> Bytes {
    switch (c.function) {
      case 1: {
        const uint32_t dest = arg32(c, 1), lsn = arg32(c, 2), count = arg32(c, 3);
        if (cd->trace) std::fprintf(stderr, "[audio] read %u sectors at %u -> %08x\n", count, lsn, dest);
        cd->read_to_ee(lsn, count, dest);
        return words({1, 0, 0, 0});
      }
      case 2:
      case 3: return words({0, 0, 0, 0});
      default: return other(c);
    }
  });

  // IOP heap: a bump allocator in the virtual IOP RAM.
  auto heap = std::make_shared<uint32_t>(0x00180000);
  sif.add_server(0x80000003, "iopheap", [heap, cd](Call& c) -> Bytes {
    switch (c.function) {
      case 1: {  // alloc(size)
        const uint32_t size = (arg32(c, 0) + 63) & ~63u, addr = *heap;
        if (addr + size > 0x001F0000) return words({0});
        *heap += size;
        return words({addr});
      }
      case 2: return words({0});  // free
      case 3: {                   // load file(addr, path)
        const uint32_t addr = arg32(c, 0);
        const std::string path = arg_str(c, 4, 256);
        const auto e = cd->disc->find(path);
        if (!e) return words({uint32_t(-1)});
        std::vector<uint8_t> buf;
        if (!cd->disc->read_file(*e, buf)) return words({uint32_t(-1)});
        auto& ram = cd->sif->iop_ram();
        for (size_t i = 0; i < buf.size(); ++i) ram[(addr + i) & (ram.size() - 1)] = buf[i];
        return words({0});
      }
      default:
        std::fprintf(stderr, "[iop] heap function %u not implemented\n", c.function);
        return words({0});
    }
  });
}

}  // namespace ballas::iop
