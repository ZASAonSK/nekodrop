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
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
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

// Host command IDs used by the INIT/runtime and monitor setup sequences
// (itlwm if_iwmreg.h). Keeping them here avoids magic numbers in the session.
constexpr uint8_t kCmdAlive = 0x01;
constexpr uint8_t kReplyError = 0x02;
constexpr uint8_t kInitCompleteNotif = 0x04;
constexpr uint8_t kPhyContextCmd = 0x08;
constexpr uint8_t kAddSta = 0x18;
constexpr uint8_t kScdQueueCfg = 0x1d;
constexpr uint8_t kMacContextCmd = 0x28;
constexpr uint8_t kBindingContextCmd = 0x2b;
constexpr uint8_t kTimeQuotaCmd = 0x2c;
constexpr uint8_t kPhyConfigCmd = 0x6a;
constexpr uint8_t kPowerTableCmd = 0x77;
constexpr uint8_t kMacPowerTable = 0xa9;
constexpr uint8_t kTxAntConfigCmd = 0x98;
constexpr uint8_t kBtConfig = 0x9b;
constexpr uint8_t kMcastFilterCmd = 0xd0;
constexpr uint8_t kSfCfgCmd = 0xd1;
constexpr uint8_t kBeaconFilterCmd = 0xd2;
constexpr uint8_t kReplyRxMpduCmd = 0xc1;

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
  uint16_t bc_ent = 2;     // SCD byte-count entry for this slot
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

  CmdHeader h{code, flags, slot_index, static_cast<uint8_t>(regs::g_cmd_queue)};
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
  out.doorbell = static_cast<uint32_t>((regs::g_cmd_queue << 8) | (tfd_index & 0xFF));
  return true;
}

// ---- 802.11 injection (IWM_TX_CMD 0x1c, gen2) ----------------------------
// struct iwm_tx_cmd is 56 bytes; itlwm splits the command across TB0 (first
// 20 bytes = narrow header + 16 bytes of tx_cmd) and TB1 (the rest plus the
// 802.11 header/frame). We use the same split but put the whole frame in TB1
// (4-byte padded), which is valid for a non-aggregated monitor inject queue.
constexpr size_t kTxCmdBytes = 56;
constexpr size_t kTxTb0Bytes = 20;
constexpr uint8_t kTxQueue = 15;      // IWM_AUX_QUEUE (non-DQA)
constexpr uint8_t kMonitorStaId = 2;  // IWM_MONITOR_STA_ID
constexpr uint32_t kTxFlagStaRate = 1u << 4;
// Injected frames carry an explicit rate, as iwm_tx_fill_cmd does for
// multicast and management frames: the monitor station has no LQ table, so
// IWM_TX_CMD_FLG_STA_RATE left the firmware without a rate to send at.
// OFDM 6 Mb/s (PLCP 13) on the first valid TX antenna (RATE_MCS_ANT_POS 14).
inline uint8_t g_tx_ant = 0x1;
constexpr uint32_t kRate6MPlcp = 13;
inline uint32_t tx_ant_bits() {
  uint8_t ant = g_tx_ant & 0x7;
  ant = ant & 1 ? 1 : ant & 2 ? 2 : ant & 4 ? 4 : 1;
  return uint32_t(ant) << 14; // RATE_MCS_ANT_POS
}
inline uint32_t inject_rate_n_flags() { return kRate6MPlcp | tx_ant_bits(); }

// Unicast data rates for awdl::RateLadder steps on a one-stream card
// (rate_n_flags v1): 0 legacy 24M (PLCP 9); 1-3 HT MCS 4/5/7 at 20 MHz;
// 4-6 VHT 1SS MCS 4/7/8 at 80 MHz (RATE_MCS_VHT_MSK 1<<26, width 2<<11).
inline uint32_t ladder_rate_n_flags(unsigned step) {
  static const uint8_t mcs[7] = {0, 4, 5, 7, 4, 7, 8};
  if (step == 0 || step > 6) return 9u | tx_ant_bits();
  if (step <= 3) return (1u << 8) | mcs[step] | tx_ant_bits();
  return (1u << 26) | (2u << 11) | mcs[step] | tx_ant_bits();
}
constexpr uint32_t kTxFlagSeqCtl = 1u << 13;

inline bool type_needs_pad(size_t hdrlen) { return (hdrlen & 3) != 0 && hdrlen > 10; }

inline bool prepare_tx(uint8_t *slot_va, size_t slot_cap,
                       uint8_t *tfd_va, size_t tfd_cap,
                       uint8_t slot_index, const uint8_t *frame, size_t len,
                       uint64_t slot_pa, uint64_t scratch_pa,
                       PreparedCmd &out, std::string &error,
                       uint32_t rate_n_flags = 0, uint8_t data_retries = 3,
                       bool want_ack = true, int qid = -1,
                       uint8_t sta_id = kMonitorStaId) {
  const uint8_t q = static_cast<uint8_t>(qid < 0 ? regs::g_tx_queue : qid);
  if (!frame || len == 0 || len > kMaxPayload) { error = "invalid TX frame"; return false; }
  // iwm_tx: the 802.11 header must end on a 4-byte boundary in the command
  // buffer; a 26-byte QoS data header gets 2 bytes of padding (MH_PAD).
  size_t hdrlen = len;
  if (len >= 2) {
    const uint8_t fc0 = frame[0], fc1 = frame[1];
    const uint8_t type = fc0 & 0x0C;
    if (type == 0x08) {                       // data
      hdrlen = ((fc1 & 0x03) == 0x03) ? 30 : 24;
      if (fc0 & 0x80) hdrlen += 2;            // QoS
      if ((fc0 & 0x80) && (fc1 & 0x80)) hdrlen += 4; // +HTC
    } else if (type == 0x00) {
      hdrlen = 24;                            // management
    } else {
      hdrlen = 10;                            // control: no padding needed
    }
    if (hdrlen > len) hdrlen = len;
  }
  const size_t pad = (type_needs_pad(hdrlen) && hdrlen < len) ? 4 - (hdrlen & 3) : 0;
  const size_t total = kCmdHeaderBytes + kTxCmdBytes + len + pad;
  if (!slot_va || slot_cap < total + 4) { error = "TX slot too small"; return false; }
  if (!tfd_va || (size_t(slot_index) + 1) * dma::kTfdBytes > tfd_cap) {
    error = "TX TFD ring too small"; return false;
  }
  std::memset(slot_va, 0, slot_cap);
  CmdHeader h{0x1c, 0, slot_index, q};
  encode_header(h, slot_va);
  uint8_t *tx = slot_va + kCmdHeaderBytes;
  auto w16 = [&](size_t off, uint16_t v) {
    tx[off] = static_cast<uint8_t>(v);
    tx[off + 1] = static_cast<uint8_t>(v >> 8);
  };
  auto w32 = [&](size_t off, uint32_t v) {
    for (int b = 0; b < 4; ++b) tx[off + b] = static_cast<uint8_t>(v >> (8 * b));
  };
  w16(0, static_cast<uint16_t>(len));
  // As iwm_tx: BT_DIS always, ACK for unicast receivers, SEQ_CTL so the
  // firmware numbers the frames, MH_PAD + OFFLD_PAD when padded.
  const uint8_t ftype = (len >= 1) ? (frame[0] & 0x0C) : 0;
  const bool qos_data = ftype == 0x08 && (frame[0] & 0x80) && len >= 26;
  // iwl_mvm_set_tx_cmd: QoS data uses its own TID and keeps its sequence
  // number; other data is TID_NON_QOS (0); management is MAX_TID_COUNT (8).
  uint8_t tid = 8;
  if (qos_data) tid = frame[24] & 0x0F;
  else if (ftype == 0x08) tid = 0;
  uint32_t flags = (1u << 12) /* BT_DIS */;
  if (!qos_data) flags |= kTxFlagSeqCtl;
  if (want_ack && len >= 10 && !(frame[4] & 0x01) && (frame[0] & 0x0C) != 0x04)
    flags |= 1u << 3;                     // ACK
  if (pad) { flags |= 1u << 20; w16(2, 1u << 13); }
  w32(4, flags);                          // explicit rate (below)
  // rate_n_flags: the caller's (unicast data rate ladder) or OFDM 6M.
  w32(12, rate_n_flags ? rate_n_flags : inject_rate_n_flags());
  tx[16] = sta_id;
  tx[17] = 0;                            // sec_ctl: no encryption
  w32(40, 0xFFFFFFFFu);                 // life_time infinite
  // dram_lsb_ptr: the scratch field inside this very TX command, as
  // iwl_trans_pcie_tx / iwm_tx do (cmd header + offsetof(tx_cmd, scratch)).
  (void)scratch_pa;
  const uint64_t scratch_in_cmd = slot_pa + kCmdHeaderBytes + 8;
  w32(44, static_cast<uint32_t>(scratch_in_cmd & 0xFFFFFFFFu));
  tx[48] = static_cast<uint8_t>(scratch_in_cmd >> 32);
  tx[49] = 3;                            // rts_retry_limit
  tx[50] = data_retries;                 // data_retry_limit
  tx[51] = tid;                          // tid_tspec
  // pm_frame_timeout: PM_FRAME_MGMT (2) for management except action (0).
  if (ftype == 0x00 && (frame[0] & 0xF0) != 0xD0) w16(52, 2);
  std::memcpy(tx + kTxCmdBytes, frame, hdrlen);
  std::memcpy(tx + kTxCmdBytes + hdrlen + pad, frame + hdrlen, len - hdrlen);

  // iwm_tx: TB0 = first 20 bytes, TB1 = rest of the command + 802.11 header
  // + pad, TB2 = the frame body (exact length).
  const size_t head = kCmdHeaderBytes + kTxCmdBytes + hdrlen + pad;
  const size_t body = len - hdrlen;
  dma::Tfd tfd;
  tfd.num_tbs = body ? 3 : 2;
  tfd.tbs.push_back({static_cast<uint32_t>(slot_pa & 0xFFFFFFFFu),
                     dma::TfdTb::encode_hi_len(0, kTxTb0Bytes)});
  tfd.tbs.push_back({static_cast<uint32_t>((slot_pa + kTxTb0Bytes) & 0xFFFFFFFFu),
                     dma::TfdTb::encode_hi_len(0, static_cast<uint16_t>(head - kTxTb0Bytes))});
  if (body)
    tfd.tbs.push_back({static_cast<uint32_t>((slot_pa + head) & 0xFFFFFFFFu),
                       dma::TfdTb::encode_hi_len(0, static_cast<uint16_t>(body))});
  tfd.encode(tfd_va + slot_index * dma::kTfdBytes, dma::kTfdBytes);

  out.slot_index = slot_index;
  out.tfd_index = slot_index;
  out.total_bytes = total;
  // iwm_tx kicks with the index past the new TFD (ring->cur after ++), as
  // the command channel does; writing slot_index left this frame unqueued.
  out.doorbell = static_cast<uint32_t>((q << 8) | ((slot_index + 1u) & 0xFF));
  // iwm_update_sched: len + CRC(4) + delimiter(4), rounded to dwords.
  out.bc_ent = static_cast<uint16_t>(((len + 8 + 3) / 4) | (sta_id << 12));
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
  bool firmware_error = false; // REPLY_ERROR (0x02) for this command slot
  uint32_t error_type = 0;
  uint8_t error_cmd_id = 0;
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
    if (idx == want_idx && qid_ok && code == kReplyError) {
      // struct iwm_error_resp: error_type, cmd_id, reserved, bad_cmd_seq_num,
      // error_service, timestamp. error_type=0 means UNKNOWN_CMD (typically the
      // INIT ucode rejecting a REGULAR-only command such as PHY_CONTEXT).
      out.found = true;
      out.firmware_error = true;
      out.code = code;
      out.flags = flags;
      out.idx = idx;
      out.qid = qid;
      out.payload = payload;
      out.payload_len = payload_len;
      out.error_type = payload_len >= 4 ? rd32le(payload) : 0;
      out.error_cmd_id = payload_len >= 5 ? payload[4] : 0;
      // Use a sentinel callers can never mistake for a firmware status word.
      out.status = 0xFFFFFFFEu;
      return true;
    }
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
    // Advance to the next packet: iwm_rx_pkt / iwl_pcie_rx_handle_rb round
    // each packet up to FH_RSCSR_FRAME_ALIGN (0x40). A 4-byte step misread
    // every packet after the first in a shared RB (missed replies).
    const size_t step = (4 + static_cast<size_t>(frame_len) + 0x3F) & ~size_t(0x3F);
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
                                  uint8_t tx_ant = 0x3, uint8_t rx_ant = 0x3,
                                  uint8_t id = 0, unsigned width = 20) {
  std::memset(out, 0, kPhyContextBytes);
  auto w32 = [&](size_t off, uint32_t v) {
    for (int b = 0; b < 4; ++b) out[off + b] = static_cast<uint8_t>(v >> (8 * b));
  };
  w32(0, id);  // id_and_color = PHY id, color 0
  w32(4, 1);   // action = FW_CTXT_ACTION_ADD
  w32(8, 0);   // apply_time = immediate
  w32(12, 0);  // tx_param_color
  out[16] = channel <= 14 ? 1 : 0; // band: 1 = 2.4 GHz, 0 = 5 GHz
  out[17] = channel;
  // width: IWM_PHY_VHT_CHANNEL_MODE20/40/80 = 0/1/2. ctrl_pos says where
  // the control channel sits in the 80 MHz block: 1_BELOW 0, 2_BELOW 1,
  // 1_ABOVE 4, 2_ABOVE 5 (iwm_phy_ctxt_cmd_data / iwl_mvm_get_ctrl_pos).
  out[18] = 0;
  out[19] = 0;
  if (channel > 14 && width >= 80) {
    static const uint8_t centers[] = {42, 58, 106, 122, 138, 155};
    for (uint8_t centre : centers) {
      const int off = int(channel) - int(centre);
      if (off < -6 || off > 6) continue;
      out[18] = 2;
      out[19] = off == -6 ? 1 : off == -2 ? 0 : off == 2 ? 4 : 5;
      break;
    }
  }
  w32(20, tx_ant);                              // txchain_info
  w32(24, (rx_ant << 1) | (1u << 10) | (1u << 12)); // rxchain_info: valid<<1, cnt<<10, mimo_cnt<<12
  w32(28, 0);  // acquisition_data
  w32(32, 0);  // dsp_cfg_flags
}

// struct iwm_mac_ctx_cmd (API v1), monitor/listener flavour, 148 bytes:
//   hdr(16) addr(16) rates/filters(24) qos_flags(4) ac[5]*8(40) union(48)
// The union's largest member is iwm_mac_data_p2p_sta (sta 44 + ctwin 4), so
// the command is 148 bytes (Linux sizeof(struct iwl_mac_ctx_cmd)). At 140 /
// 144 the AC 3168 ucode waited for the missing bytes and hit its watchdog
// (0x34), or asserted BAD_COMMAND on the next command.
// monitor path (itlwm iwm_mac_ctxt_cmd_common early-return + monitor filters):
//   mac_type=LISTENER(2), tsf_id=0, bssid=broadcast, filter=promisc|ctrl|grp|
//   beacon|probe_req|crc32, rates/qos/ac/union all zero.
constexpr size_t kMacContextBytes = 148;
inline void build_mac_context_cmd(uint8_t out[kMacContextBytes],
                                  const uint8_t addr[6], uint32_t action = 1,
                                  bool associated = false, uint32_t mac_type = 2) {
  std::memset(out, 0, kMacContextBytes);
  auto w32 = [&](size_t off, uint32_t v) {
    for (int b = 0; b < 4; ++b) out[off + b] = static_cast<uint8_t>(v >> (8 * b));
  };
  w32(0, 0);      // id_and_color = MAC(0,0)
  w32(4, action); // ADD/MODIFY/REMOVE
  w32(8, mac_type); // IWM_FW_MAC_TYPE_LISTENER (2) by default; BSS_STA = 5
  w32(12, 0);     // tsf_id = TSF_A
  if (addr) std::memcpy(out + 16, addr, 6);   // node_addr @16, reserved @22
  std::memset(out + 24, 0xFF, 6);             // bssid @24 = broadcast, reserved @30
  // filter_flags @52: cck_rates@32 ofdm@36 protection@40 cck_short@44
  // short_slot@48 filter@52 qos@56 ac[5]@60..99 union@100..147
  constexpr uint32_t kFilter =
      (1u << 0) | (1u << 1) | (1u << 2) | (1u << 6) | (1u << 11) | (1u << 12);
  w32(52, kFilter);
  // iwl_mvm_mac_ctxt_cmd_common fills these for every MAC type, listener
  // included (OpenBSD's monitor path leaves them zero). With fifos_mask 0
  // in every AC the AC 3168's ucode wedged on MAC ADD (watchdog 0x34).
  // Basic ack rates: CCK 1/2/5.5/11, OFDM 6/12/24.
  w32(32, 0x0F);
  w32(36, 0x15);
  // ac[txf] = {le16 cw_min, le16 cw_max, u8 aifsn, u8 fifos_mask, le16 txop}
  // at 60 + 8*txf, txf = iwm_ac_to_tx_fifo: BE 1, BK 0, VI 2, VO 3, with the
  // 802.11 default EDCA set (txop in 32 us units, as edca_txop = txop * 32).
  struct Ac { uint8_t txf; uint16_t cw_min, cw_max; uint8_t aifsn; uint16_t txop; };
  static const Ac kAc[4] = {
      {1, 15, 1023, 3, 0},        // BE
      {0, 15, 1023, 7, 0},        // BK
      {2, 7, 15, 2, 94 * 32},     // VI
      {3, 3, 7, 2, 47 * 32},      // VO
  };
  for (const auto &a : kAc) {
    uint8_t *p = out + 60 + 8 * a.txf;
    p[0] = static_cast<uint8_t>(a.cw_min); p[1] = static_cast<uint8_t>(a.cw_min >> 8);
    p[2] = static_cast<uint8_t>(a.cw_max); p[3] = static_cast<uint8_t>(a.cw_max >> 8);
    p[4] = a.aifsn;
    p[5] = static_cast<uint8_t>(1u << a.txf);
    p[6] = static_cast<uint8_t>(a.txop); p[7] = static_cast<uint8_t>(a.txop >> 8);
  }
  w32(56, 1); // qos_flags = MAC_QOS_FLG_UPDATE_EDCA
  (void)associated; // monitor path leaves the union zero regardless of assoc
}

// struct iwm_binding_cmd_v1, 24 bytes: id_and_color, action, macs[3], phy.
// macs[0]=MAC(0,0)=0, macs[1..2]=INVALID, phy=PHY(0,0)=0. lmac_id omitted in
// v1 (used when CDB is not supported, which is the 3165 case).
constexpr size_t kBindingCmdBytes = 24;
inline void build_binding_cmd(uint8_t out[kBindingCmdBytes], uint32_t action = 1) {
  std::memset(out, 0, kBindingCmdBytes);
  auto w32 = [&](size_t off, uint32_t v) {
    for (int b = 0; b < 4; ++b) out[off + b] = static_cast<uint8_t>(v >> (8 * b));
  };
  w32(0, 0);           // id_and_color = PHY(0,0)
  w32(4, action);      // ADD/MODIFY/REMOVE
  w32(8, 0);           // macs[0] = MAC(0,0)
  w32(12, 0xFFFFFFFFu); // macs[1] = INVALID
  w32(16, 0xFFFFFFFFu); // macs[2] = INVALID
  w32(20, 0);          // phy = PHY(0,0)
}

// REPLY_ADD_STA (0x18), struct iwm_add_sta_cmd (48 B), monitor/listener flavour
// (itlwm iwm_add_sta_cmd with ic_opmode == IEEE80211_M_MONITOR):
//   sta_id = IWM_MONITOR_STA_ID(2), station_type = GENERAL_PURPOSE(1),
//   addr = etheranyaddr (zeros), tfd_queue_msk = 1 << IWM_AUX_QUEUE(15).
// This station is what makes the uCode deliver RX frames to the host in
// monitor mode; without it only ALIVE/notifications arrive.
constexpr size_t kAddStaCmdBytes = 48; // v10; v7 is 44 bytes (no station_type)
struct AddStaParams {
  uint8_t sta_id = 2;        // IWM_MONITOR_STA_ID
  uint32_t mac_id = 0;       // MAC(0,0) for monitor; 4 for AUX
  uint8_t station_type = 1;  // IWM_STA_GENERAL_PURPOSE
  uint32_t queue_mask = 1u << 15;
  bool sta_type_api = false; // UCODE_API_STA_TYPE -> v10 layout
  const uint8_t *addr = nullptr; // nullptr = etheranyaddr (all zeros)
};

inline void build_add_sta_cmd_ex(uint8_t *out, size_t cap,
                                 const AddStaParams &p) {
  const size_t n = p.sta_type_api ? kAddStaCmdBytes : kAddStaCmdBytes - 4;
  if (cap < n) return;
  std::memset(out, 0, n);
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
  w32(4, p.mac_id);                       // mac_id_n_color
  if (p.addr) std::memcpy(out + 8, p.addr, 6);
  // etheranyaddr is 00:00:00:00:00:00 (OpenBSD if_ethersubr.c; iwx
  // add_monitor_sta). ff:ff:ff:ff:ff:ff made the ucode treat everything
  // sent through this station as group traffic: one attempt, no ACK
  // awaited, status 0x83 with failure_frame 0 for every unicast frame.
  else std::memset(out + 8, 0x00, 6);
  out[16] = p.sta_id;
  out[17] = 0;                            // modify_mask = 0 for ADD
  // itlwm sets the FAT/MIMO masks even for monitor stations.
  w32(24, (3u << 26) | (3u << 28));       // station_flags_msk
  if (p.sta_type_api) out[35] = p.station_type; // v10 only
  w32(40, p.queue_mask);                  // tfd_queue_msk (same offset in v7/v10)
}

inline void build_add_sta_cmd(uint8_t out[kAddStaCmdBytes]) {
  build_add_sta_cmd_ex(out, kAddStaCmdBytes, AddStaParams{});
}

// struct iwm_bt_coex_cmd, 8 bytes (IWM_BT_CONFIG 0x9b).
constexpr size_t kBtConfigBytes = 8;
inline void build_bt_config_cmd(uint8_t out[kBtConfigBytes]) {
  std::memset(out, 0, kBtConfigBytes);
  // iwm_send_bt_init_conf: mode IWM_BT_COEX_WIFI (3), modules HIGH_BAND_RET.
  // Linux's BT_COEX_NW (1) did not bring back the combo card's Bluetooth
  // advertising and the ucode asserted 0xEDC mid-transfer with it.
  out[0] = 0x03;
  out[4] = 1u << 4;
}

// struct iwm_phy_cfg_cmd, 12 bytes (IWM_PHY_CONFIGURATION_CMD 0x6a).
constexpr size_t kPhyConfigBytes = 12;
inline void build_phy_cfg_cmd(uint8_t out[kPhyConfigBytes], uint32_t phy_cfg,
                              uint32_t flow_trigger, uint32_t event_trigger) {
  std::memset(out, 0, kPhyConfigBytes);
  auto w32 = [&](size_t off, uint32_t v) {
    for (int b = 0; b < 4; ++b) out[off + b] = static_cast<uint8_t>(v >> (8 * b));
  };
  w32(0, phy_cfg);
  w32(4, flow_trigger);
  w32(8, event_trigger);
}

// struct iwm_sf_cfg_cmd, 92 bytes (IWM_REPLY_SF_CFG_CMD 0xd1).
constexpr size_t kSfCfgBytes = 92;
inline void build_sf_cfg_cmd(uint8_t out[kSfCfgBytes], uint32_t state,
                             bool full_on_timeouts = false,
                             uint32_t full_on_watermark = 8192) {
  std::memset(out, 0, kSfCfgBytes);
  auto w32 = [&](size_t off, uint32_t v) {
    for (int b = 0; b < 4; ++b) out[off + b] = static_cast<uint8_t>(v >> (8 * b));
  };
  w32(0, state);
  w32(4, 4096);  // watermark[LONG_DELAY_ON] = SCAN
  w32(8, full_on_watermark); // MIMO2 (8192) unassociated; LEGACY (4096) for a non-HT node
  // Each scenario is {AGING, IDLE} (iwm_sf_full_timeout[_def]).
  static const uint32_t kDef[5][2] = {
      {400, 160}, {400, 160}, {400, 160}, {400, 160}, {400, 160}};
  static const uint32_t kFull[5][2] = {
      {2016, 320}, {2016, 320}, {10016, 2016}, {2016, 320}, {2016, 320}};
  for (int i = 0; i < 5; ++i) {
    for (int j = 0; j < 2; ++j) {
      w32(12 + (i * 2 + j) * 4, 1000000); // long_delay_timeouts
      const uint32_t v = full_on_timeouts ? kFull[i][j] : kDef[i][j];
      w32(52 + (i * 2 + j) * 4, v);        // full_on_timeouts
    }
  }
}

// struct iwm_scd_txq_cfg_cmd, 12 bytes (IWM_SCD_QUEUE_CFG 0x1d).
constexpr size_t kScdQueueCfgBytes = 12;
inline void build_scd_queue_cfg_cmd(uint8_t out[kScdQueueCfgBytes], uint8_t qid,
                                    uint8_t sta_id, uint8_t fifo, uint16_t ssn,
                                    uint8_t tid, bool aggregate) {
  std::memset(out, 0, kScdQueueCfgBytes);
  out[0] = 0;                 // token
  out[1] = sta_id;
  out[2] = tid;
  out[3] = qid;
  out[4] = 1;                 // enable
  out[5] = aggregate ? 1 : 0;
  out[6] = fifo;
  out[7] = 64;                // IWM_FRAME_LIMIT
  out[8] = static_cast<uint8_t>(ssn);
  out[9] = static_cast<uint8_t>(ssn >> 8);
}

// struct iwm_mcast_filter_cmd, 12 bytes with no address list.
constexpr size_t kMcastFilterBytes = 12;
inline void build_mcast_filter_cmd(uint8_t out[kMcastFilterBytes],
                                   const uint8_t addr[6]) {
  std::memset(out, 0, kMcastFilterBytes);
  out[0] = 1; // filter_own
  out[3] = 1; // pass_all
  if (addr) std::memcpy(out + 4, addr, 6);
}

// struct iwm_device_power_cmd, 4 bytes; monitor leaves power save disabled.
constexpr size_t kPowerTableBytes = 4;
inline void build_power_table_cmd(uint8_t out[kPowerTableBytes]) {
  std::memset(out, 0, kPowerTableBytes);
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
      const size_t step = (4 + static_cast<size_t>(flen) + 0x3F) & ~size_t(0x3F);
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
                 const std::vector<uint64_t> *slot_phys_pages = nullptr,
                 unsigned ring_entries = kCmdQueueEntries)
      : _hw(hw), _ring(cmd_ring), _slots(cmd_slots), _sched(sched),
        _slot_phys(slot_phys_pages), _ring_entries(ring_entries) {}

  // Program the command queue's TFD ring base. Called after apm_init, before
  // firmware upload (itlwm iwm_nic_tx_init runs inside iwm_nic_init there).
  void program_base() {
    _hw.write32(regs::FH_MEM_CBBC_QUEUE(regs::g_cmd_queue),
                static_cast<uint32_t>((_ring.pa >> 8) & 0x0FFFFFFFu));
  }

  // Called on every poll while waiting for a reply (the session uses it to
  // hand RX buffers back once air frames are flowing).
  std::function<void()> on_wait;

  // A hardware reset (INIT -> REGULAR ucode reload) clears the firmware's
  // command queue state. Restart our TFD index from slot 0 to stay in sync.
  void reset() { _cur = 0; }

  // itlwm iwm_update_sched: write the byte-count table entry for this TFD so
  // the SCD knows the slot holds a command. For host commands itlwm passes
  // len=0 (the real byte count lives in the TFD's hi_n_len), so
  // bc_ent = howmany(0 + CRC(4) + delim(4), 4) = 2, sta_id = 0. Passing the
  // command length here (e.g. 16 instead of 2) makes the SCD read past the
  // buffer and the uCode silently ignores the doorbell.
  void update_sched(unsigned cur) { update_sched(regs::g_cmd_queue, cur, 2); }

  // Generic SCD byte-count table write; qid 9 commands use bc_ent=2, data
  // queues use howmany(len + CRC + delimiter, 4) | (sta_id << 12).
  void update_sched(unsigned qid, unsigned cur, uint16_t bc_ent) {
    if (!_sched.va || _sched.size < (qid + 1) * kBcTableStride) return;
    uint8_t *tbl = _sched.va + qid * kBcTableStride;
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
    // Commands are serial (this method waits for the reply), so a small ring
    // of physical pages is enough. The firmware command index and TFD slot
    // still use the full `idx`; only the command DATA page wraps. Derive the
    // ring size from the mapped segment so it works for 256-page and reused
    // small-page layouts alike.
    const size_t nslots = std::max<size_t>(1, _slots.size / dma::kDmaPageBytes);
    const size_t slot_i = size_t(idx) % nslots;
    uint8_t *slot_va = _slots.va + slot_i * dma::kDmaPageBytes;
    // AWE view pages are VA-contiguous but physically scattered; use the real
    // physical frame for this slot so the uCode reads the command we wrote.
    const uint64_t slot_pa = (_slot_phys && slot_i < _slot_phys->size())
                                 ? (*_slot_phys)[slot_i]
                                 : _slots.pa + slot_i * dma::kDmaPageBytes;

    PreparedCmd pc;
    if (!prepare_command(slot_va, dma::kDmaPageBytes, _ring.va, _ring.size,
                         idx, idx, code, flags, payload, payload_len,
                         slot_pa, pc, error)) {
      return 0xFFFFFFFFu;
    }
    update_sched(idx);

    const unsigned next = (_cur + 1) % _ring_entries;
    const uint32_t doorbell = static_cast<uint32_t>((regs::g_cmd_queue << 8) | next);

    auto kick = [&]() {
      if (!nic_lock(_hw)) return false;
      _hw.write32(regs::FH_MEM_CBBC_QUEUE(regs::g_cmd_queue),
                  static_cast<uint32_t>((_ring.pa >> 8) & 0x0FFFFFFFu));
      _hw.write32(regs::HBUS_TARG_WRPTR, doorbell);
      nic_unlock(_hw);
      return true;
    };
    auto scan = [&](uint32_t &status) {
      // Bounded by wall time: sleep_us(500) can take ~15 ms on Windows, so
      // 1500 polls were ~20 s per attempt and a dead ucode stalled bring-up
      // for a minute, past the service's readiness deadline.
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
      for (unsigned p = 0; std::chrono::steady_clock::now() < deadline; ++p) {
        (void)p;
        for (size_t b = 0; b < rb_count; ++b) {
          CmdResponse resp;
          if (find_response(rx_buffers.va + b * dma::kDmaPageBytes,
                            dma::kDmaPageBytes, code, static_cast<uint8_t>(regs::g_cmd_queue), idx, resp)) {
            if (resp.firmware_error) {
              char eb[96];
              std::snprintf(eb, sizeof(eb),
                            "cmd: firmware REPLY_ERROR for slot %u: type=0x%X cmd=0x%02X",
                            unsigned(idx), resp.error_type, resp.error_cmd_id);
              error = eb;
              // Distinguish a firmware rejection from a missing reply.
              status = 0xFFFFFFFEu;
              return true;
            }
            status = resp.status;
            return true;
          }
        }
        if (on_wait) on_wait();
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
  unsigned _ring_entries = kCmdQueueEntries;         // TFD ring length (power of 2)
  unsigned _cur = 0;
};

} // namespace iwm::cmd
