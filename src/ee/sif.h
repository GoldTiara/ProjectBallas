// SPDX-License-Identifier: GPL-3.0-or-later
//
// EE side of the SIF (the EE <-> IOP link), with a virtual IOP behind it.
//
// The game talks to the IOP through SIF DMA transfers carrying SIFCMD
// packets: system commands (init, set register) and RPC (bind, call). Until
// the IOP is emulated, this class plays the IOP: it receives the packets,
// answers them like the IOP's SIFCMD/SIFRPC modules would, and runs RPC
// servers implemented in C++ (registered with add_server).
//
// Answers are queued and delivered as SIF0 DMA completions (DMAC channel 5
// interrupts) by the kernel, so the game sees them asynchronously.
#pragma once
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "runtime/context.h"

namespace ballas::ee {

class Sif {
 public:
  // An RPC call as seen by a server: the request bytes the EE sent (which the
  // server may modify in place, as IOP servers do with their receive buffer)
  // and the size of the reply the EE expects back.
  struct Call {
    uint32_t sid;
    uint32_t function;          // rpc_number
    std::vector<uint8_t> data;  // send buffer contents
    uint32_t recv_size;         // bytes the client wants back
    void* user = nullptr;       // the EE Context, for servers that write EE memory
  };
  using Server = std::function<std::vector<uint8_t>(Call&)>;

  explicit Sif(Context& c);

  // Syscalls.
  uint32_t set_dma(uint32_t transfers, uint32_t count);
  int32_t dma_stat(uint32_t id) const;
  void set_reg(uint32_t reg, uint32_t value);
  int32_t get_reg(uint32_t reg) const;

  void add_server(uint32_t sid, std::string name, Server server);

  // Queues a SIFCMD packet (header + payload words) for the EE, as an IOP
  // module would with sceSifSendCmd.
  void send_command(uint32_t cid, const std::vector<uint32_t>& words) { send_to_ee(cid, words); }

  // Virtual IOP memory (2 MB), for servers that read or write it.
  std::vector<uint8_t>& iop_ram() { return iop_ram_; }
  Context& ee() { return c_; }

  // Packets waiting to be delivered to the EE.
  bool has_pending() const { return !pending_.empty(); }
  // Writes the next packet into the EE receive buffer; returns false if none.
  bool deliver_one();

  bool trace = false;

 private:
  struct Packet {
    std::vector<uint8_t> bytes;  // header + payload
  };
  struct ServerInfo {
    std::string name;
    Server fn;
    uint32_t iop_buf = 0;   // IOP address of the receive buffer given to clients
    uint32_t iop_data = 0;  // IOP address used as the server data pointer
  };

  void handle_command(uint32_t iop_addr);
  void send_to_ee(uint32_t cid, const std::vector<uint32_t>& words);
  ServerInfo& server(uint32_t sid);

  uint32_t iop_read32(uint32_t addr) const;

  Context& c_;
  std::vector<uint8_t> iop_ram_;
  std::map<uint32_t, uint32_t> sysregs_;  // 0x80000000.. (SUBADDR, MAINADDR, RPCINIT)
  std::map<uint32_t, uint32_t> regs_;     // MSCOM, SMCOM, MSFLAG, SMFLAG
  uint32_t ee_pktbuf_ = 0;
  uint32_t next_dma_id_ = 1;
  std::deque<Packet> pending_;
  std::map<uint32_t, ServerInfo> servers_;
  uint32_t next_iop_alloc_ = 0x00100000;
};

}  // namespace ballas::ee
