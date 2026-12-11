// SPDX-License-Identifier: GPL-2.0-only
/* Phase 4: FH (flow handler) DMA queue layout for the 7000-series.
 *
 * This is a STRUCTURE + GEOMETRY skeleton, not a working DMA engine:
 *  - TFD (transmit frame descriptor) and RBD (receive buffer descriptor)
 *    layouts, byte-for-byte matching itlwm struct iwm_tfd / iwm_rb_status.
 *  - Ring geometry (256 entries, 32 KiB CB, 4 KiB RB) and the CSR/FH
 *    configuration values that a real port writes through HwAccess.
 *  - A DoorbellPlan: the ordered list of CSR writes that arm RX and enable
 *    a TX channel. Generated offline so the sequence can be reviewed and
 *    unit-tested before it is ever applied to hardware.
 *
 * No physical pages are locked and no register is touched here. That needs
 * the DMA pool (AWE / AllocateUserPhysicalPages) and a real HwAccess, both
 * deliberately deferred to a real-card port.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "iwm_regs.h"

namespace iwm::dma {

// ---- Descriptor layouts (packed on the wire; we model offsets explicitly) ----

// struct iwm_tfd_tb: { uint32 lo; uint16 hi_n_len; } -- 6 bytes.
// hi_n_len bits 0..3 = DMA address [35:32], bits 4..15 = buffer length.
struct TfdTb {
  uint32_t lo = 0;
  uint16_t hi_n_len = 0;

  static constexpr uint16_t encode_hi_len(uint8_t hi, uint16_t len) {
    return static_cast<uint16_t>((hi & 0x0F) | ((len & 0x0FFF) << 4));
  }
};

// A TFD is 128 bytes: 3 reserved + num_tbs + 20*6 (tbs) + 4 pad.
// The first TB is reserved for the device and num_tbs counts real TBs.
// TBs are packed 6 bytes apart on the wire; sizeof(TfdTb) is 8 (padding),
// which put TB1/TB2 2 and 4 bytes off and made the FH DMA fault (HW_ERR)
// on the first multi-TB TFD (every injected frame; commands use one TB).
constexpr size_t kTfdBytes = 128;
constexpr size_t kTfdTbOff = 4;                 // after reserved[3] + num_tbs
constexpr size_t kTfdTbBytes = 6;               // packed iwm_tfd_tb
constexpr size_t kTfdPadOff = kTfdTbOff + regs::NUM_OF_TBS * kTfdTbBytes; // 124
static_assert(kTfdPadOff == 124, "iwm_tfd layout");

struct Tfd {
  uint8_t num_tbs = 0;
  std::vector<TfdTb> tbs; // at most NUM_OF_TBS

  // Serialize to the on-wire 128-byte layout (little endian).
  void encode(uint8_t *out, size_t cap) const {
    for (size_t i = 0; i < cap && i < kTfdBytes; ++i) out[i] = 0;
    if (cap < kTfdBytes) return;
    out[3] = num_tbs;
    const size_t n = tbs.size() < regs::NUM_OF_TBS ? tbs.size() : regs::NUM_OF_TBS;
    for (size_t i = 0; i < n; ++i) {
      const TfdTb &tb = tbs[i];
      uint8_t *p = out + kTfdTbOff + i * kTfdTbBytes;
      for (int b = 0; b < 4; ++b) p[b] = static_cast<uint8_t>(tb.lo >> (8 * b));
      p[4] = static_cast<uint8_t>(tb.hi_n_len & 0xFF);
      p[5] = static_cast<uint8_t>(tb.hi_n_len >> 8);
    }
  }
};

// struct iwm_rb_status: closed_rb_num / closed_fr_num / finished_rb_num /
// finished_fr_nam (16-bit each) + unused (32-bit) = 12 bytes, written by
// uCode into host DRAM. The driver reads closed_rb_num [0:11].
constexpr size_t kRbStatusBytes = 12;
struct RbStatus {
  uint16_t closed_rb_num = 0;
  uint16_t closed_fr_num = 0;
  uint16_t finished_rb_num = 0;
  uint16_t finished_fr_nam = 0;
  uint32_t unused = 0;

  static RbStatus decode(const uint8_t *b) {
    auto rd16 = [&](size_t o) {
      return static_cast<uint16_t>(b[o] | (static_cast<uint16_t>(b[o + 1]) << 8));
    };
    RbStatus s;
    s.closed_rb_num = rd16(0);
    s.closed_fr_num = rd16(2);
    s.finished_rb_num = rd16(4);
    s.finished_fr_nam = rd16(6);
    s.unused = static_cast<uint32_t>(b[8]) | (static_cast<uint32_t>(b[9]) << 8) |
               (static_cast<uint32_t>(b[10]) << 16) | (static_cast<uint32_t>(b[11]) << 24);
    return s;
  }
};

// ---- Ring geometry (constants a real port uses to size the DMA pool) ----
constexpr size_t kTxRingEntries = regs::TFD_QUEUE_SIZE_MAX;          // 256
constexpr size_t kTxRingBytes = kTxRingEntries * kTfdBytes;          // 32768
constexpr size_t kRxRingEntries = regs::RX_QUEUE_SIZE;               // 256
constexpr size_t kRxRbdBytes = 4;                                    // 1 dword per RBD
constexpr size_t kRxRingRbdBytes = kRxRingEntries * kRxRbdBytes;     // 1024
constexpr size_t kRxBufferBytes = 4096;                              // 4 KiB RB (normal)
constexpr size_t kRxStatusBytes = 8;                                 // 8-byte RX status

struct RingGeometry {
  size_t tx_ring_bytes = kTxRingBytes;
  size_t rx_rbd_bytes = kRxRingRbdBytes;
  size_t rx_buffer_bytes = kRxBufferBytes;
  size_t rx_status_bytes = kRxStatusBytes;
  size_t total_dma_bytes() const {
    return tx_ring_bytes + rx_rbd_bytes + rx_buffer_bytes * kRxRingEntries + rx_status_bytes;
  }
};

// ---- FH configuration values (what a real port writes through HwAccess) ----

// RCSR_CHNL0_CONFIG_REG: DMA enable(10) + IRQ to host + RB size 4K +
// RBD count as log2 in bits 20..23 (64 RBDs => 6) + RX timeout. Keep the
// RBDCB encoding in sync with RX_QUEUE_SIZE (see iwm_regs.h).
inline uint32_t rx_config_value() {
  return regs::FH_RCSR_RX_CONFIG_CHNL_EN_ENABLE_VAL |
         regs::FH_RCSR_CHNL0_RX_CONFIG_IRQ_DEST_INT_HOST_VAL |
         // IWM_FH_RCSR_CHNL0_RX_IGNORE_RXF_EMPTY ("HW bug"): itlwm/OpenBSD
         // and iwlwifi always set it. Without it the RX DMA can stall once
         // air frames start flowing, which wedged the AC 3168's ucode on
         // the first MAC context (watchdog 0x34).
         0x00000004u |
         (static_cast<uint32_t>(regs::RX_QUEUE_SIZE_LOG) << regs::FH_RCSR_RX_CONFIG_RBDCB_SIZE_POS) |
         (static_cast<uint32_t>(regs::RX_RB_TIMEOUT) << 4);
}

// TCSR_CHNL_TX_CONFIG_REG(ch): DMA channel enable + credit enable.
inline uint32_t tx_config_value() {
  return regs::FH_TCSR_TX_CONFIG_REG_VAL_DMA_CHNL_ENABLE |
         regs::FH_TCSR_TX_CONFIG_REG_VAL_DMA_CREDIT_ENABLE;
}

// ---- DoorbellPlan: ordered CSR writes a real port would replay ----
// Each op is (register offset, value). This is the reviewable output of the
// skeleton: on a real card an adapter feeds these to HwAccess.write32.
struct RegWrite {
  uint32_t offset = 0;
  uint32_t value = 0;
};

struct DoorbellPlan {
  std::vector<RegWrite> writes;
  std::string describe() const {
    std::string s;
    for (const auto &w : writes) {
      s += "  wr32[0x";
      const char *hex = "0123456789ABCDEF";
      for (int sh = 28; sh >= 0; sh -= 4) s += hex[(w.offset >> sh) & 0xF];
      s += "]=0x";
      for (int sh = 28; sh >= 0; sh -= 4) s += hex[(w.value >> sh) & 0xF];
      s += "\n";
    }
    return s;
  }
};

// RX arm sequence: point the status/RBD ring addresses (physical addresses
// come from the DMA pool, passed here as arguments), set the write pointer,
// then enable the channel. This is the canonical itlwm iwm_rx_ring_start order.
inline DoorbellPlan arm_rx(uint64_t status_pa, uint64_t rbd_pa) {
  DoorbellPlan p;
  auto lo = [](uint64_t a) { return static_cast<uint32_t>(a & 0xFFFFFFFFu); };
  p.writes.push_back({regs::FH_RSCSR_CHNL0_STTS_WPTR_REG, lo(status_pa >> 4)});
  p.writes.push_back({regs::FH_RSCSR_CHNL0_RBDCB_BASE_REG, lo(rbd_pa >> 8)});
  // Driver write pointer: (N - 1) rounded down to 8, the most iwlwifi ever
  // publishes. N itself equals 0 modulo the ring size.
  p.writes.push_back({regs::FH_RSCSR_CHNL0_RBDCB_WPTR_REG,
                      static_cast<uint32_t>((kRxRingEntries - 1) & ~size_t(7))});
  p.writes.push_back({regs::FH_MEM_RCSR_CHNL0_CONFIG_REG, rx_config_value()});
  return p;
}

// TX arm sequence: point a TFD circular buffer base (CBBC queue register),
// then enable the DMA channel with credit. `pa` is 256-byte aligned.
inline DoorbellPlan arm_tx(unsigned queue, uint64_t cb_pa) {
  DoorbellPlan p;
  p.writes.push_back({regs::FH_MEM_CBBC_QUEUE(queue),
                      static_cast<uint32_t>((cb_pa >> 8) & 0x0FFFFFFFu)});
  p.writes.push_back({regs::FH_TCSR_CHNL_TX_CONFIG_REG(0), tx_config_value()});
  return p;
}

// TX stop sequence: disable the channel (write 0), then poll TSSR idle.
// Returned as writes; the caller does the idle poll through HwAccess.
inline DoorbellPlan stop_tx() {
  DoorbellPlan p;
  p.writes.push_back({regs::FH_TCSR_CHNL_TX_CONFIG_REG(0), 0u});
  return p;
}

// RX stop sequence: disable then flush.
inline DoorbellPlan stop_rx() {
  DoorbellPlan p;
  p.writes.push_back({regs::FH_MEM_RCSR_CHNL0_CONFIG_REG, 0u});
  p.writes.push_back({regs::FH_RCSR_CHNL0_FLUSH_RB_REQ, 1u});
  return p;
}

} // namespace iwm::dma
