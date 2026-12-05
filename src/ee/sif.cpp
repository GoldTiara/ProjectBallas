// SPDX-License-Identifier: GPL-3.0-or-later
#include "ee/sif.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "runtime/memory.h"

namespace ballas::ee {

namespace {

constexpr uint32_t kIopRamSize = 2u << 20;
constexpr uint32_t kIopCmdBuffer = 0x0001F000;  // where the EE sends SIFCMD packets

// SIF registers (sceSifGetReg/SetReg).
constexpr uint32_t kRegSubAddr = 2, kRegSmFlag = 4;
constexpr uint32_t kSmFlagReady = 0x10000 | 0x20000 | 0x40000;  // SIFINIT | CMDINIT | BOOTEND

// SIFCMD command ids.
constexpr uint32_t kCmdChangeSaddr = 0x80000000, kCmdSetSreg = 0x80000001, kCmdInit = 0x80000002,
                   kCmdRpcEnd = 0x80000008, kCmdRpcBind = 0x80000009, kCmdRpcCall = 0x8000000A,
                   kCmdRpcRdata = 0x8000000C;

const char* cmd_name(uint32_t cid) {
  switch (cid) {
    case kCmdChangeSaddr: return "CHANGE_SADDR";
    case kCmdSetSreg: return "SET_SREG";
    case kCmdInit: return "INIT_CMD";
    case kCmdRpcEnd: return "RPC_END";
    case kCmdRpcBind: return "RPC_BIND";
    case kCmdRpcCall: return "RPC_CALL";
    case kCmdRpcRdata: return "RPC_RDATA";
    default: return "?";
  }
}

}  // namespace

Sif::Sif(Context& c) : c_(c), iop_ram_(kIopRamSize) {}

uint32_t Sif::iop_read32(uint32_t addr) const {
  uint32_t v;
  std::memcpy(&v, &iop_ram_[addr & (kIopRamSize - 4)], 4);
  return v;
}

void Sif::add_server(uint32_t sid, std::string name, Server fn) {
  ServerInfo& s = server(sid);
  s.name = std::move(name);
  s.fn = std::move(fn);
}

Sif::ServerInfo& Sif::server(uint32_t sid) {
  auto it = servers_.find(sid);
  if (it != servers_.end()) return it->second;
  ServerInfo s;
  s.iop_buf = next_iop_alloc_;
  s.iop_data = next_iop_alloc_ + 0xFF00;  // server data record lives at the end of the buffer
  next_iop_alloc_ += 0x10000;
  return servers_.emplace(sid, std::move(s)).first->second;
}

// SifDmaTransfer_t { void* src; void* dest; int size; int attr; }
uint32_t Sif::set_dma(uint32_t transfers, uint32_t count) {
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t t = transfers + i * 16;
    const uint32_t src = mem::read<uint32_t>(c_, t), dest = mem::read<uint32_t>(c_, t + 4);
    const uint32_t size = mem::read<uint32_t>(c_, t + 8);
    const uint32_t iop = dest & (kIopRamSize - 1);
    for (uint32_t b = 0; b < size && iop + b < kIopRamSize; ++b) iop_ram_[iop + b] = mem::read<uint8_t>(c_, src + b);
    if (iop == kIopCmdBuffer) handle_command(iop);
  }
  return next_dma_id_++;
}

int32_t Sif::dma_stat(uint32_t) const { return -1; }  // transfers complete immediately

void Sif::set_reg(uint32_t reg, uint32_t value) {
  if (reg & 0x80000000u) sysregs_[reg] = value;
  else regs_[reg] = value;
}

int32_t Sif::get_reg(uint32_t reg) const {
  if (reg & 0x80000000u) {
    auto it = sysregs_.find(reg);
    return it == sysregs_.end() ? 0 : int32_t(it->second);
  }
  switch (reg) {
    case kRegSmFlag: return int32_t(kSmFlagReady);
    case kRegSubAddr: return int32_t(kIopCmdBuffer);
    default: {
      auto it = regs_.find(reg);
      return it == regs_.end() ? 0 : int32_t(it->second);
    }
  }
}

void Sif::handle_command(uint32_t a) {
  // SifCmdHeader_t: psize:8 | dsize:24, dest, cid, opt
  const uint32_t w0 = iop_read32(a), cid = iop_read32(a + 8), opt = iop_read32(a + 12);
  const uint32_t psize = w0 & 0xFF;
  auto arg = [&](int i) { return iop_read32(a + 16 + uint32_t(i) * 4); };
  if (trace) std::fprintf(stderr, "[sif] EE -> IOP %s (0x%08x) size %u opt %u\n", cmd_name(cid), cid, psize, opt);

  switch (cid) {
    case kCmdInit:
      if (opt == 0) {
        ee_pktbuf_ = arg(0);  // where IOP -> EE packets go
      } else {
        // RPC init: the IOP answers by setting software register 0 (RPCINIT).
        send_to_ee(kCmdSetSreg, {0, 1});
      }
      break;
    case kCmdChangeSaddr:
      ee_pktbuf_ = arg(0);
      break;
    case kCmdRpcBind: {
      // rec_id, pkt_addr, rpc_id, cd, sid
      const uint32_t pkt_addr = arg(1), rpc_id = arg(2), cd = arg(3), sid = arg(4);
      ServerInfo& s = server(sid);
      std::fprintf(stderr, "[sif] bind server 0x%08x%s%s\n", sid, s.name.empty() ? "" : " ", s.name.c_str());
      // RPC_END: rec_id, pkt_addr, rpc_id, cd, cid, sd, buf, cbuf
      send_to_ee(kCmdRpcEnd, {0, pkt_addr, rpc_id, cd, kCmdRpcBind, s.iop_data, s.iop_buf, s.iop_buf});
      break;
    }
    case kCmdRpcCall: {
      // rec_id, pkt_addr, rpc_id, cd, rpc_number, send_size, recvbuf, recv_size, rmode, sd
      const uint32_t pkt_addr = arg(1), rpc_id = arg(2), cd = arg(3), fno = arg(4), send_size = arg(5),
                     recvbuf = arg(6), recv_size = arg(7), sd = arg(9);
      uint32_t sid = 0;
      ServerInfo* srv = nullptr;
      for (auto& [id, s] : servers_)
        if (s.iop_data == sd) { sid = id; srv = &s; }
      Call call{sid, fno, {}, recv_size, &c_};
      if (trace) std::fprintf(stderr, "[sif]   call 0x%08x fn 0x%x (send %u, recv %u -> %08x)\n", sid, fno, send_size, recv_size, recvbuf);
      if (srv) {
        const uint32_t base = srv->iop_buf & (kIopRamSize - 1);
        const uint32_t n = std::min(send_size, kIopRamSize - base);
        call.data.assign(iop_ram_.begin() + base, iop_ram_.begin() + base + n);
      }
      std::vector<uint8_t> reply;
      if (srv && srv->fn) {
        reply = srv->fn(call);
        // The server may have updated its receive buffer; clients can read it back with RPC_RDATA.
        const uint32_t base = srv->iop_buf & (kIopRamSize - 1);
        std::copy_n(call.data.begin(), std::min<size_t>(call.data.size(), kIopRamSize - base), iop_ram_.begin() + base);
      } else {
        std::fprintf(stderr, "[sif] call to unimplemented server 0x%08x sd %08x fn %u (send %u, recv %u)\n", sid, sd, fno,
                     send_size, recv_size);
      }
      reply.resize(recv_size, 0);
      for (uint32_t b = 0; b < recv_size; ++b) mem::write<uint8_t>(c_, recvbuf + b, reply[b]);
      send_to_ee(kCmdRpcEnd, {0, pkt_addr, rpc_id, cd, kCmdRpcCall, sd, 0, 0});
      break;
    }
    case kCmdRpcRdata: {
      // rec_id, pkt_addr, rpc_id, recvbuf (client), src (IOP), dest (EE), size
      const uint32_t pkt_addr = arg(1), rpc_id = arg(2), recvbuf = arg(3), src = arg(4), dest = arg(5),
                     size = arg(6);
      for (uint32_t b = 0; b < size; ++b)
        mem::write<uint8_t>(c_, dest + b, iop_ram_[(src + b) & (kIopRamSize - 1)]);
      send_to_ee(kCmdRpcEnd, {0, pkt_addr, rpc_id, recvbuf, kCmdRpcRdata, 0, 0, 0});
      break;
    }
    case 0x80000003:  // RESET_CMD (IOP reboot with a module image): nothing to reboot
      if (trace) std::fprintf(stderr, "[sif] IOP reset ignored\n");
      break;
    default:
      std::fprintf(stderr, "[sif] unhandled command 0x%08x\n", cid);
      break;
  }
}

void Sif::send_to_ee(uint32_t cid, const std::vector<uint32_t>& words) {
  Packet p;
  const uint32_t psize = 16 + uint32_t(words.size()) * 4;
  p.bytes.resize(psize);
  const uint32_t hdr[4] = {psize, 0, cid, 0};
  std::memcpy(p.bytes.data(), hdr, 16);
  std::memcpy(p.bytes.data() + 16, words.data(), words.size() * 4);
  pending_.push_back(std::move(p));
}

bool Sif::deliver_one() {
  if (pending_.empty() || !ee_pktbuf_) return false;
  const Packet p = std::move(pending_.front());
  pending_.pop_front();
  if (trace) {
    uint32_t cid;
    std::memcpy(&cid, p.bytes.data() + 8, 4);
    std::fprintf(stderr, "[sif] IOP -> EE %s\n", cmd_name(cid));
  }
  for (size_t i = 0; i < p.bytes.size(); ++i) mem::write<uint8_t>(c_, ee_pktbuf_ + uint32_t(i), p.bytes[i]);
  return true;
}

}  // namespace ballas::ee
