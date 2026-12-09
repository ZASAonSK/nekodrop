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

  dma::Tfd tfd;
  tfd.num_tbs = 1;
  const size_t total = kCmdHeaderBytes + payload_len;
  // Split when the whole command does not fit in the first TB's inline budget.
  constexpr size_t kFirstTb = 12; // iwm_tfd first TB inline capacity
  if (total > kFirstTb) {
    tfd.tbs.push_back({static_cast<uint32_t>(cmd_pa & 0xFFFFFFFFu),
                       dma::TfdTb::encode_hi_len(0, static_cast<uint16_t>(kCmdHeaderBytes))});
    tfd.tbs.push_back({static_cast<uint32_t>((cmd_pa + kCmdHeaderBytes) & 0xFFFFFFFFu),
                       dma::TfdTb::encode_hi_len(0, static_cast<uint16_t>(payload_len))});
    tfd.num_tbs = 2;
  } else {
    tfd.tbs.push_back({static_cast<uint32_t>(cmd_pa & 0xFFFFFFFFu),
                       dma::TfdTb::encode_hi_len(0, static_cast<uint16_t>(total))});
  }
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
                          uint8_t want_qid, uint8_t want_idx,
                          CmdResponse &out) {
  size_t offset = 0;
  const size_t minsz = 4 + 4; // len_n_flags + cmd_header
  while (offset + minsz <= rb_bytes) {
    const uint8_t *pkt = rb + offset;
    const uint32_t lnf = rd32le(pkt);
    const uint32_t frame_len = lnf & 0x3FFF;
    if (lnf == 0xFFFFFFFFu || frame_len < 4 ||
        offset + 4 + frame_len > rb_bytes) break;
    const uint8_t code = pkt[4];
    const uint8_t flags = pkt[5];
    const uint8_t idx = pkt[6];
    const uint8_t qid = pkt[7];
    const size_t payload_len = frame_len - 4; // minus iwm_cmd_header
    const uint8_t *payload = pkt + 8;
    if ((qid & 0x7F) == want_qid && idx == want_idx) {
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
    // Advance to the next packet (4-byte aligned).
    const size_t step = 4 + ((frame_len + 3) & ~size_t(3));
    if (step == 0) break;
    offset += step;
  }
  return false;
}

} // namespace iwm::cmd
