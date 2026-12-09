// SPDX-License-Identifier: GPL-2.0-only
/* Host-command channel for the Intel 7000-series (3165/3168/7265), ported
 * from itlwm's iwm_send_cmd_pdu / iwm_device_cmd / iwm_cmd_header.
 *
 * The firmware runs a command queue (IWM_CMD_QUEUE = 9, no DQA on these
 * cards). Each command is a 4-byte narrow header {code, flags, idx, qid}
 * followed by the payload, placed in one host-DMA buffer. A 128-byte gen2
 * TFD descriptor in the command queue's circular buffer points at it, and a
 * single MMIO write to HBUS_TARG_WRPTR = (qid << 8) | idx rings the doorbell.
 * The firmware answers with an RX packet whose hdr.qid/hdr.idx echo the
 * request; a generic reply carries a 4-byte status (struct iwm_cmd_response).
 *
 * Encoding and response matching are pure functions here so they can be
 * unit-tested offline; applying the doorbell and pumping RX is done by the
 * caller through HwAccess / the AWE DMA pool.
 */
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "iwm_dma.h"
#include "iwm_dma_pool.h"
#include "iwm_fwload.h"
#include "iwm_regs.h"

namespace iwm::cmd {

// HwAccess lives in iwm::hw; bring the helpers we need into scope.
using hw::HwAccess;

// ---- Narrow command header (struct iwm_cmd_header, 4 bytes) ----
struct CmdHeader {
  uint8_t code = 0;  // command opcode (low byte)
  uint8_t flags = 0; // 0 for narrow; wide commands use this as group id
  uint8_t idx = 0;   // command slot index, echoed in the response
  uint8_t qid = 0;   // command queue id (9), echoed in the response
};

constexpr size_t kCmdHeaderBytes = 4;
constexpr size_t kMaxPayload = 4096 - 4 - kCmdHeaderBytes; // itlwm IWM_MAX_CMD_PAYLOAD_SIZE
constexpr unsigned kCmdQueue = 9;                          // IWM_CMD_QUEUE (non-DQA)
constexpr size_t kCmdQueueEntries = 256;                   // command queue TFD slots
// TX scheduler byte-count table (struct iwm_agn_scd_bc_tbl): 256 + 64 u16 per
// queue. SCD_DRAM_BASE_ADDR points here; the uCode will NOT process a TFD
// whose tfd_offset[cur] is zero. iwm_update_sched() writes this before kicking.
constexpr size_t kTfdQueueSizeMax = 256;
constexpr size_t kTfdQueueBcDup = 64;
constexpr size_t kBcEntriesPerQueue = kTfdQueueSizeMax + kTfdQueueBcDup; // 320
constexpr size_t kBcTableStride = kBcEntriesPerQueue * 2;                // 640 B
constexpr size_t kMaxQueues = 31;
constexpr size_t kBcTableBytes = kMaxQueues * kBcTableStride;            // ~19.8 KiB

// Encode a narrow command header into 4 little-endian bytes.
inline void encode_header(const CmdHeader &h, uint8_t out[kCmdHeaderBytes]) {
  out[0] = h.code;
  out[1] = h.flags;
  out[2] = h.idx;
  out[3] = h.qid;
}

inline CmdHeader decode_header(const uint8_t in[kCmdHeaderBytes]) {
  return CmdHeader{in[0], in[1], in[2], in[3]};
}

// ---- Command slot: one DMA page holding [header][payload] ----
struct PreparedCmd {
  uint8_t slot_index = 0;
  uint32_t doorbell = 0;   // value to write to HBUS_TARG_WRPTR
  size_t tfd_index = 0;    // index in the command queue TFD ring
  size_t total_bytes = 0;  // header + payload
};

// Build one command into `cmd_va` (a 4 KiB-aligned DMA buffer) and the TFD at
// `tfd_va + tfd_index * kTfdBytes`. Returns the doorbell write value; the
// caller performs nic_lock, the MMIO writes, and nic_unlock.
//
// The first TB carries the whole command when it fits in 12 bytes (itlwm
// iwm_tfd first TB is the inline area), otherwise TB0 holds the 4-byte header
// and TB1 points at the payload. 7000-series is 32-bit DMA, so addresses are
// truncated to 32 bits (the AWE pool guarantees sub-4-GiB frames).
inline bool prepare_command(uint8_t *cmd_va, size_t cmd_cap,
                            uint8_t *tfd_va, size_t tfd_cap,
                            uint8_t slot_index, size_t tfd_index,
                            uint8_t code, uint8_t flags,
                            const uint8_t *payload, size_t payload_len,
                            uint64_t cmd_pa, PreparedCmd &out,
                            std::string &error) {
  if (payload_len > kMaxPayload) { error = "command payload too large"; return false; }
  if (!cmd_va || cmd_cap < kCmdHeaderBytes + payload_len) { error = "command buffer too small"; return false; }
  if (!tfd_va || (tfd_index + 1) * dma::kTfdBytes > tfd_cap) { error = "TFD ring too small"; return false; }

  CmdHeader h{code, flags, slot_index, static_cast<uint8_t>(kCmdQueue)};
  encode_header(h, cmd_va);
  if (payload_len) std::memcpy(cmd_va + kCmdHeaderBytes, payload, payload_len);

  // itlwm iwm_send_cmd: one TB holds the whole command (header + payload),
  // with hi_n_len = hi_addr_bits | ((hdrlen + paylen) << 4).
  dma::Tfd tfd;
  tfd.num_tbs = 1;
  const size_t total = kCmdHeaderBytes + payload_len;
  tfd.tbs.push_back({static_cast<uint32_t>(cmd_pa & 0xFFFFFFFFu),
                     dma::TfdTb::encode_hi_len(0, static_cast<uint16_t>(total))});
  tfd.encode(tfd_va + tfd_index * dma::kTfdBytes, dma::kTfdBytes);

  out.slot_index = slot_index;
  out.tfd_index = tfd_index;
  out.total_bytes = total;
  out.doorbell = static_cast<uint32_t>((kCmdQueue << 8) | (tfd_index & 0xFF));
  return true;
}

// ---- Response matching ---------------------------------------------------
// RX packet (gen2): [len_n_flags:4][code:1][flags:1][idx:1][qid:1][payload...]
// A command response echoes the command's qid and idx in hdr. The generic
// payload begins with a 4-byte status (struct iwm_cmd_response).
struct CmdResponse {
  bool found = false;
  uint8_t code = 0;
  uint8_t flags = 0;
  uint8_t idx = 0;
  uint8_t qid = 0;
  uint32_t status = 0;
  const uint8_t *payload = nullptr;
  size_t payload_len = 0;
};

inline uint32_t rd32le(const uint8_t *p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}
inline uint16_t rd16le(const uint8_t *p) {
  return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

// Scan one 4 KiB RX buffer for a packet whose (qid, idx) matches a pending
// command. Packet framing mirrors itlwm iwm_rx_pkt_valid: len_n_flags low 14
// bits = bytes after the 4-byte length word; skip the all-ones invalid marker.
inline bool find_response(const uint8_t *rb, size_t rb_bytes,
                          uint8_t want_code, uint8_t want_qid, uint8_t want_idx,
                          CmdResponse &out) {
  size_t offset = 0;
  const size_t minsz = 4 + 4; // len_n_flags + cmd_header
  while (offset + minsz <= rb_bytes) {
    const uint8_t *pkt = rb + offset;
    const uint32_t lnf = rd32le(pkt);
    const uint32_t frame_len = lnf & 0x3FFF;
    if (lnf == 0xFFFFFFFFu || lnf == 0 || frame_len < 4 ||
        offset + 4 + frame_len > rb_bytes) break;
    const uint8_t code = pkt[4];
    const uint8_t flags = pkt[5];
    const uint8_t idx = pkt[6];
    const uint8_t qid = pkt[7];
    const size_t payload_len = frame_len - 4; // minus iwm_cmd_header
    const uint8_t *payload = pkt + 8;
    // Command replies carry the command's opcode as the packet code and echo
    // its idx/qid (qid may have bit 7 set = reply-from-firmware). Requiring the
    // opcode avoids mistaking the ALIVE notification (code 0x01) for a reply.
    const bool qid_ok = (qid & 0x7F) == want_qid || (qid & 0x7F) == 0;
    if (code == want_code && idx == want_idx && qid_ok) {
      out.found = true;
      out.code = code;
      out.flags = flags;
      out.idx = idx;
      out.qid = qid;
      out.payload = payload;
      out.payload_len = payload_len;
      out.status = payload_len >= 4 ? rd32le(payload) : 0;
      return true;
    }
    // Advance to the next packet (4-byte aligned), like itlwm iwm_rx_pkt.
    const size_t step = 4 + ((frame_len + 3) & ~size_t(3));
    if (step == 0) break;
    offset += step;
  }
  return false;
}

// Count non-empty RX packets across all receive buffers (excluding invalid
// markers). Used to tell whether the card started delivering frames after
// monitor contexts were set up.
inline size_t count_rx_packets(const dma::DmaSegment &buffers, size_t rb_count) {
  size_t n = 0;
  for (size_t b = 0; b < rb_count; ++b) {
    const uint8_t *rb = buffers.va + b * dma::kDmaPageBytes;
    const uint32_t lnf = rd32le(rb);
    const uint32_t flen = lnf & 0x3FFF;
    if (lnf && lnf != 0xFFFFFFFFu && flen >= 4) ++n;
  }
  return n;
}

// ---- Monitor setup command builders (7000-series, itlwm iwm_auth path) ----
// struct iwm_phy_context_cmd (API v1), 36 bytes, packed:
//   [0] id_and_color [4] action [8] apply_time [12] tx_param_color
//   [16] ci{band,channel,width,ctrl_pos} [20] txchain_info [24] rxchain_info
//   [28] acquisition_data [32] dsp_cfg_flags
constexpr size_t kPhyContextBytes = 36;
inline void build_phy_context_cmd(uint8_t out[kPhyContextBytes], uint8_t channel,
                                  uint8_t tx_ant = 0x3, uint8_t rx_ant = 0x3) {
  std::memset(out, 0, kPhyContextBytes);
  auto w32 = [&](size_t off, uint32_t v) {
    for (int b = 0; b < 4; ++b) out[off + b] = static_cast<uint8_t>(v >> (8 * b));
  };
  w32(0, 0);   // id_and_color = id 0, color 0
  w32(4, 1);   // action = FW_CTXT_ACTION_ADD
  w32(8, 0);   // apply_time = immediate
  w32(12, 0);  // tx_param_color
  out[16] = channel <= 14 ? 1 : 0; // band: 1 = 2.4 GHz, 0 = 5 GHz
  out[17] = channel;
  out[18] = 0; // width = 20 MHz
  out[19] = 0; // ctrl_pos = 1_BELOW
  w32(20, tx_ant);                              // txchain_info
  w32(24, (rx_ant << 1) | (1u << 10) | (1u << 12)); // rxchain_info: valid<<1, cnt<<10, mimo_cnt<<12
  w32(28, 0);  // acquisition_data
  w32(32, 0);  // dsp_cfg_flags
}

// struct iwm_mac_ctx_cmd (API v1), monitor/listener flavour, 132 bytes:
//   hdr(16) addr(16) rates/filters(24) qos_flags(4) ac[5]*8(40) union(32)
// monitor path (itlwm iwm_mac_ctxt_cmd_common early-return + monitor filters):
//   mac_type=LISTENER(2), tsf_id=0, bssid=broadcast, filter=promisc|ctrl|grp|
//   beacon|probe_req|crc32, rates/qos/ac/union all zero.
constexpr size_t kMacContextBytes = 132;
inline void build_mac_context_cmd(uint8_t out[kMacContextBytes],
                                  const uint8_t addr[6]) {
  std::memset(out, 0, kMacContextBytes);
  auto w32 = [&](size_t off, uint32_t v) {
    for (int b = 0; b < 4; ++b) out[off + b] = static_cast<uint8_t>(v >> (8 * b));
  };
  w32(0, 0);   // id_and_color = 0
  w32(4, 1);   // action = ADD
  w32(8, 2);   // mac_type = IWM_FW_MAC_TYPE_LISTENER
  w32(12, 0);  // tsf_id = TSF_A
  if (addr) std::memcpy(out + 16, addr, 6);   // node_addr @16, reserved @22
  std::memset(out + 24, 0xFF, 6);             // bssid @24 = broadcast, reserved @30
  // filter_flags @52: cck_rates@32 ofdm@36 protection@40 cck_short@44
  // short_slot@48 filter@52 qos@56 ac[5]@60..99 union@100..131
  constexpr uint32_t kFilter =
      (1u << 0) | (1u << 1) | (1u << 2) | (1u << 6) | (1u << 11) | (1u << 12);
  w32(52, kFilter);
}

// struct iwm_binding_cmd_v1, 24 bytes: id_and_color, action, macs[3], phy.
// macs[0]=MAC(0,0)=0, macs[1..2]=INVALID, phy=PHY(0,0)=0. lmac_id omitted in
// v1 (used when CDB is not supported, which is the 3165 case).
constexpr size_t kBindingCmdBytes = 24;
inline void build_binding_cmd(uint8_t out[kBindingCmdBytes]) {
  std::memset(out, 0, kBindingCmdBytes);
  auto w32 = [&](size_t off, uint32_t v) {
    for (int b = 0; b < 4; ++b) out[off + b] = static_cast<uint8_t>(v >> (8 * b));
  };
  w32(0, 0);           // id_and_color = PHY(0,0)
  w32(4, 1);           // action = ADD
  w32(8, 0);           // macs[0] = MAC(0,0)
  w32(12, 0xFFFFFFFFu); // macs[1] = INVALID
  w32(16, 0xFFFFFFFFu); // macs[2] = INVALID
  w32(20, 0);          // phy = PHY(0,0)
}

// REPLY_ADD_STA (0x18), struct iwm_add_sta_cmd (48 B), monitor/listener flavour
// (itlwm iwm_add_sta_cmd with ic_opmode == IEEE80211_M_MONITOR):
//   sta_id = IWM_MONITOR_STA_ID(2), station_type = GENERAL_PURPOSE(1),
//   addr = broadcast, tfd_queue_msk = 1 << IWM_AUX_QUEUE(15).
// This station is what makes the uCode deliver RX frames to the host in
// monitor mode; without it only ALIVE/notifications arrive.
constexpr size_t kAddStaCmdBytes = 48;
inline void build_add_sta_cmd(uint8_t out[kAddStaCmdBytes]) {
  std::memset(out, 0, kAddStaCmdBytes);
  auto w16 = [&](size_t off, uint16_t v) {
    out[off] = static_cast<uint8_t>(v);
    out[off + 1] = static_cast<uint8_t>(v >> 8);
  };
  auto w32 = [&](size_t off, uint32_t v) {
    for (int b = 0; b < 4; ++b) out[off + b] = static_cast<uint8_t>(v >> (8 * b));
  };
  out[0] = 0;                             // add_modify = ADD
  out[1] = 0;                             // awake_acs
  w16(2, 0xFFFF);                         // tid_disable_tx = all (no BA)
  w32(4, 0);                              // mac_id_n_color = MAC(0,0)
  std::memset(out + 8, 0xFF, 6);          // addr = broadcast (etheranyaddr)
  out[17] = 2;                            // sta_id = IWM_MONITOR_STA_ID
  out[18] = 0;                            // modify_mask
  // station_flags / station_flags_msk left 0: no aggregation in monitor.
  out[35] = 1;                            // station_type = IWM_STA_GENERAL_PURPOSE
  w32(40, 1u << 15);                      // tfd_queue_msk = 1 << IWM_AUX_QUEUE
}

// Diagnostic: dump the RX status and the first bytes of each receive buffer
// so a real-card run reveals whether a reply landed and where. Only RBs whose
// len_n_flags looks valid (not all-ones) are shown.
inline std::string dump_rx(const dma::DmaSegment &rx_buffers, size_t rb_count,
                           const dma::DmaSegment &status) {
  std::string s;
  const uint8_t *st = status.va;
  char b[32];
  std::snprintf(b, sizeof(b), "rx-status closed=%u finished=%u",
                rd16le(st + 0), rd16le(st + 4));
  s += b;
  for (size_t i = 0; i < std::min<size_t>(rb_count, 4); ++i) {
    const uint8_t *rb = rx_buffers.va + i * dma::kDmaPageBytes;
    size_t off = 0;
    unsigned npkt = 0;
    while (off + 8 <= dma::kDmaPageBytes && npkt < 6) {
      const uint32_t lnf = rd32le(rb + off);
      const uint32_t flen = lnf & 0x3FFF;
      if (lnf == 0 || lnf == 0xFFFFFFFFu || flen < 4 ||
          off + 4 + flen > dma::kDmaPageBytes) break;
      std::snprintf(b, sizeof(b), " | RB%u.p%u off=%u lnf=%08X len=%u code=%02X/%02X idx=%u qid=%02X",
                    unsigned(i), npkt, unsigned(off), lnf, flen,
                    rb[off + 4], rb[off + 5], rb[off + 6], rb[off + 7]);
      s += b;
      if (flen >= 8) {
        s += " data=";
        for (size_t k = 0; k < std::min<size_t>(12, flen); ++k) {
          std::snprintf(b, sizeof(b), "%02X", rb[off + 8 + k]); s += b;
        }
      }
      const size_t step = 4 + ((flen + 3) & ~size_t(3));
      off += step;
      ++npkt;
    }
  }
  return s;
}

// ---- Command channel: sends commands through queue 9 and waits for replies -
// Holds two DMA regions prepared by the caller from the AWE pool:
//   cmd_ring  : kCmdQueueEntries * kTfdBytes  (gen2 TFD descriptors, 256B-aligned)
//   cmd_slots : kCmdQueueEntries * 4096       (one page per in-flight command)
// Replies arrive as RX packets in the caller's RxAliveRing receive buffers;
// find_response() scans those buffers for the (qid, idx) we are waiting on.
class CommandChannel {
 public:
  CommandChannel(HwAccess &hw, const dma::DmaBuf &cmd_ring,
                 const dma::DmaBuf &cmd_slots, const dma::DmaBuf &sched,
                 const std::vector<uint64_t> *slot_phys_pages = nullptr)
      : _hw(hw), _ring(cmd_ring), _slots(cmd_slots), _sched(sched),
        _slot_phys(slot_phys_pages) {}

  // Program the command queue's TFD ring base. Called after apm_init, before
  // firmware upload (itlwm iwm_nic_tx_init runs inside iwm_nic_init there).
  void program_base() {
    _hw.write32(regs::FH_MEM_CBBC_QUEUE(kCmdQueue),
                static_cast<uint32_t>((_ring.pa >> 8) & 0x0FFFFFFFu));
  }

  // itlwm iwm_update_sched: write the byte-count table entry for this TFD so
  // the SCD knows the slot holds a command. For host commands itlwm passes
  // len=0 (the real byte count lives in the TFD's hi_n_len), so
  // bc_ent = howmany(0 + CRC(4) + delim(4), 4) = 2, sta_id = 0. Passing the
  // command length here (e.g. 16 instead of 2) makes the SCD read past the
  // buffer and the uCode silently ignores the doorbell.
  void update_sched(unsigned cur) {
    if (!_sched.va || _sched.size < (kCmdQueue + 1) * kBcTableStride) return;
    const uint16_t bc_ent = 2; // howmany(4 + 4, 4) | (sta_id 0 << 12)
    uint8_t *tbl = _sched.va + kCmdQueue * kBcTableStride;
    for (unsigned dup = 0; dup < 2; ++dup) {
      const size_t slot = dup ? kTfdQueueSizeMax + (cur % kTfdQueueBcDup)
                              : (cur % kTfdQueueSizeMax);
      const size_t off = slot * 2;
      tbl[off] = static_cast<uint8_t>(bc_ent & 0xFF);
      tbl[off + 1] = static_cast<uint8_t>(bc_ent >> 8);
    }
  }

  // Send a narrow command and optionally wait for its generic reply.
  // `rb`/`rb_count` are the RX receive buffers to scan for the response.
  uint32_t send(uint8_t code, uint8_t flags, const uint8_t *payload,
                size_t payload_len, bool want_resp,
                const dma::DmaSegment &rx_buffers, size_t rb_count,
                std::string &error) {
    using namespace fwload;
    const uint8_t idx = static_cast<uint8_t>(_cur & 0xFF);
    uint8_t *slot_va = _slots.va + size_t(idx) * dma::kDmaPageBytes;
    // AWE view pages are VA-contiguous but physically scattered; use the real
    // physical frame for this slot so the uCode reads the command we wrote.
    const uint64_t slot_pa = (_slot_phys && idx < _slot_phys->size())
                                 ? (*_slot_phys)[idx]
                                 : _slots.pa + size_t(idx) * dma::kDmaPageBytes;

    PreparedCmd pc;
    if (!prepare_command(slot_va, dma::kDmaPageBytes, _ring.va, _ring.size,
                         idx, idx, code, flags, payload, payload_len,
                         slot_pa, pc, error)) {
      return 0xFFFFFFFFu;
    }
    update_sched(idx);

    const unsigned next = (_cur + 1) % kCmdQueueEntries;
    const uint32_t doorbell = static_cast<uint32_t>((kCmdQueue << 8) | next);

    auto kick = [&]() {
      if (!nic_lock(_hw)) return false;
      _hw.write32(regs::FH_MEM_CBBC_QUEUE(kCmdQueue),
                  static_cast<uint32_t>((_ring.pa >> 8) & 0x0FFFFFFFu));
      _hw.write32(regs::HBUS_TARG_WRPTR, doorbell);
      nic_unlock(_hw);
      return true;
    };
    auto scan = [&](uint32_t &status) {
      for (unsigned p = 0; p < 1500; ++p) {
        for (size_t b = 0; b < rb_count; ++b) {
          CmdResponse resp;
          if (find_response(rx_buffers.va + b * dma::kDmaPageBytes,
                            dma::kDmaPageBytes, code, kCmdQueue, idx, resp)) {
            status = resp.status;
            return true;
          }
        }
        sleep_us(500);
      }
      return false;
    };

    if (!want_resp) {
      if (!kick()) { error = "cmd: nic_lock failed"; return 0xFFFFFFFFu; }
      _cur = next;
      return 0;
    }

    // The 3165 intermittently drops the first command after ALIVE. Re-kick
    // the SAME slot/index up to 3 times (a new index would orphan a late
    // reply and break (qid,idx) matching -- the earlier retry bug).
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
      if (!kick()) { error = "cmd: nic_lock failed"; return 0xFFFFFFFFu; }
      uint32_t status = 0;
      if (scan(status)) { _cur = next; return status; }
    }
    _cur = next;
    char cb[16];
    std::snprintf(cb, sizeof(cb), "%02X", code);
    error = "cmd: no response for code 0x" + std::string(cb);
    return 0xFFFFFFFFu;
  }

 private:
  HwAccess &_hw;
  dma::DmaBuf _ring;
  dma::DmaBuf _slots;
  dma::DmaBuf _sched;
  const std::vector<uint64_t> *_slot_phys = nullptr; // real per-page PA for slots
  unsigned _cur = 0;
};

} // namespace iwm::cmd
