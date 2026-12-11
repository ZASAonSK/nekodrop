// SPDX-License-Identifier: GPL-2.0-only
/* Firmware bring-up for the Intel 7000-series (3165/3168/7265), ported from
 * itlwm commit 96ff71e (ItlIwm::iwm_apm_init / iwm_start_fw / iwm_load_firmware_7000 /
 * iwm_firmware_load_chunk). All device access goes through HwAccess (regproxy
 * MMIO in --fw-bringup), and each firmware chunk is staged through one DMA-safe
 * AWE buffer whose physical address is handed to the FH service channel.
 *
 * The stages run in the exact hardware order and every stage appends a log
 * line + records the CSR state, so a real-card run is self-documenting:
 *   1. ack interrupts; disable master
 *   2. apm_init: chicken bits, HAP wake, INIT_DONE, wait MAC_CLOCK_READY,
 *      then (under nic_lock) enable the DMA clock and disable L1-Active
 *   3. nic_config-ish: clear rfkill handshake bits, enable fwload interrupt
 *   4. for each SEC_RT/SEC_INIT section: upload in <=128 KiB chunks through
 *      FH service channel 9 (TFDIB ctrl0/1 + SRAM dst addr), poll TFDB_VALID
 *   5. release CSR_RESET (ucode starts), wait for CSR_INT alive bit
 *
 * This is deliberately NOT a full radio: no RX/TX rings are armed for traffic
 * and no frames are sent. It proves the card accepts the firmware and reaches
 * alive/ready -- the gate before a real monitor-mode port can be attempted.
 */
#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "iwm_dma_pool.h"
#include "iwm_firmware.h"
#include "iwm_hw.h"
#include "iwm_regs.h"
#include "iwm_upload.h"

namespace iwm::fwload {

// HwAccess lives in the sibling namespace iwm::hw; bring it into scope so the
// function signatures below can use the unqualified name.
using hw::HwAccess;

struct BringUpLog {
  std::vector<std::string> lines;
  void add(const std::string &s) { lines.push_back(s); }
};

// Sanity-check the ported register constants (offline self-test).
inline bool regs_ok() {
  using namespace regs;
  return FH_SRVC_CHNL == 9 && FH_TFDIB_CTRL0_REG(9) == 0x1948 &&
         FH_SRVC_CHNL_SRAM_ADDR_REG(9) == 0x19C8 &&
         FH_MEM_TB_MAX_LENGTH == 0x20000 &&
         HBUS_TARG_PRPH_WADDR == 0x444 && APMG_CLK_EN_REG == 0x3004 &&
         FH_TCSR_CHNL_TX_CONFIG_REG(9) == 0x1D00 + 9 * 0x20 &&
         (FH_TCSR_CHNL_TX_BUF_STS_REG_POS_TB_NUM == 20) &&
         CSR_RESET_REG_FLAG_SW_RESET == 0x80 &&
         CSR_INT_BIT_FH_RX == (1u << 31) && CSR_INT_BIT_SW_ERR == (1u << 25) &&
         CSR_INT_BIT_HW_ERR == (1u << 29) &&
         (CSR_INI_SET_MASK & CSR_INT_BIT_ALIVE) != 0 &&
         (CSR_INI_SET_MASK & CSR_INT_BIT_FH_TX) != 0 &&
         CSR_HW_IF_CONFIG_REG_BIT_NIC_READY == 0x00400000;
}

inline void sleep_us(unsigned us) {
  std::this_thread::sleep_for(std::chrono::microseconds(us));
}

// nic_lock: acquire MAC access via CSR_GP_CNTRL MAC_ACCESS_REQ, wait for the
// hardware to grant it. Mirrors iwm_nic_lock (set MAC_ACCESS_REQ, poll until
// MAC_CLOCK_READY stays set). Returns false on timeout.
// While set, nic_unlock() leaves MAC_ACCESS_REQ asserted. The 7000 family
// must not doze while host commands are in flight (iwm_send_cmd takes the
// NIC lock for the first queued command and iwm_cmd_done drops it after the
// last; iwm_init_hw holds it across the whole REGULAR sequence; Linux calls
// it apmg_wake_up_wa). The session sets this for the REGULAR bring-up.
inline bool g_hold_mac_access = false;

inline bool nic_lock(HwAccess &hw, unsigned max_polls = 1000) {
  hw.set_bits(regs::CSR_GP_CNTRL, regs::CSR_GP_CNTRL_REG_FLAG_MAC_ACCESS_REQ);
  for (unsigned i = 0; i < max_polls; ++i) {
    const uint32_t v = hw.read32(regs::CSR_GP_CNTRL);
    // iwm_nic_lock: clock ready AND not going to sleep.
    if ((v & (regs::CSR_GP_CNTRL_REG_FLAG_MAC_CLOCK_READY |
              regs::CSR_GP_CNTRL_REG_FLAG_GOING_TO_SLEEP)) ==
            regs::CSR_GP_CNTRL_REG_FLAG_MAC_CLOCK_READY &&
        (v & regs::CSR_GP_CNTRL_REG_FLAG_MAC_ACCESS_REQ))
      return true;
    sleep_us(10);
  }
  return false;
}

inline void nic_unlock(HwAccess &hw) {
  if (g_hold_mac_access) return;
  hw.clear_bits(regs::CSR_GP_CNTRL, regs::CSR_GP_CNTRL_REG_FLAG_MAC_ACCESS_REQ);
}

// PRPH access through the HBUS target window.
inline void write_prph(HwAccess &hw, uint32_t reg, uint32_t value) {
  hw.write32(regs::HBUS_TARG_PRPH_WADDR, (reg & 0xFFFF) | regs::PRPH_DWORD_CNT);
  hw.write32(regs::HBUS_TARG_PRPH_WDAT, value);
}
inline uint32_t read_prph(HwAccess &hw, uint32_t reg) {
  hw.write32(regs::HBUS_TARG_PRPH_RADDR, (reg & 0xFFFF) | regs::PRPH_DWORD_CNT);
  return hw.read32(regs::HBUS_TARG_PRPH_RDAT);
}
inline void set_bits_prph(HwAccess &hw, uint32_t reg, uint32_t bits) {
  write_prph(hw, reg, read_prph(hw, reg) | bits);
}
inline void clear_bits_prph(HwAccess &hw, uint32_t reg, uint32_t bits) {
  write_prph(hw, reg, read_prph(hw, reg) & ~bits);
}
inline void set_bits_mask_prph(HwAccess &hw, uint32_t reg, uint32_t bits, uint32_t mask) {
  write_prph(hw, reg, (read_prph(hw, reg) & mask) | bits);
}

// PRPH registers are only reachable while MAC access is granted; without it
// reads return junk and writes are dropped silently. Linux iwl_set_bits_prph()
// and friends grab NIC access themselves, so these do too, for callers that
// do not already hold nic_lock. They return false when access was not granted.
inline bool set_bits_prph_locked(HwAccess &hw, uint32_t reg, uint32_t bits) {
  if (!nic_lock(hw)) return false;
  set_bits_prph(hw, reg, bits);
  nic_unlock(hw);
  return true;
}
inline bool clear_bits_prph_locked(HwAccess &hw, uint32_t reg, uint32_t bits) {
  if (!nic_lock(hw)) return false;
  clear_bits_prph(hw, reg, bits);
  nic_unlock(hw);
  return true;
}
inline bool set_bits_mask_prph_locked(HwAccess &hw, uint32_t reg, uint32_t bits, uint32_t mask) {
  if (!nic_lock(hw)) return false;
  set_bits_mask_prph(hw, reg, bits, mask);
  nic_unlock(hw);
  return true;
}
inline uint32_t read_prph_locked(HwAccess &hw, uint32_t reg) {
  if (!nic_lock(hw)) return 0xFFFFFFFFu;
  const uint32_t v = read_prph(hw, reg);
  nic_unlock(hw);
  return v;
}

// Write dwords into card SRAM through the HBUS target-memory window (WADDR
// auto-increments). Caller must hold nic_lock. Mirrors itlwm iwm_write_mem;
// passing data=nullptr writes zeros (used to clear the SCD context area).
inline void write_mem_nolock(HwAccess &hw, uint32_t addr,
                             const uint32_t *data, size_t dwords) {
  hw.write32(regs::HBUS_TARG_MEM_WADDR, addr);
  for (size_t i = 0; i < dwords; ++i)
    hw.write32(regs::HBUS_TARG_MEM_WDAT, data ? data[i] : 0u);
}

// itlwm enum iwm_ucode_type: INIT and REGULAR images live in the same firmware
// container but are loaded in two separate hardware starts. Loading both at
// once leaves the card in the INIT image, which accepts only a tiny command
// set (PHY_CONTEXT is rejected with REPLY_ERROR/UNKNOWN_CMD).
enum class UcodeType { Regular = 0, Init = 1, All = 2 };

struct Result {
  enum Stage { Idle, ApmDone, FwLoaded, Alive, Ready, Failed } stage = Idle;
  bool ok() const { return stage == Ready; }
  std::string error;
  BringUpLog log;
  uint32_t sched_base = 0; // alive_resp.scd_base_ptr, needed by post_alive
  uint32_t error_table = 0; // alive_resp.error_event_table_ptr (assert dumps)
};

// A minimal RX ring used only to catch the firmware's IWM_ALIVE notification.
// The uCode posts alive_resp as an RX packet (code=0x01) into a receive buffer;
// it is NOT read from a fixed SRAM address. These three segments come from the
// AWE pool: rx-status (iwm_rb_status), rx-rbd (RBD array), rx-buffers (4 KiB each).
struct RxAliveRing {
  const dma::DmaSegment *status = nullptr;
  const dma::DmaSegment *rbd = nullptr;
  const dma::DmaSegment *buffers = nullptr;
  size_t rb_count = 0;
  bool ready() const { return status && status->mapped() && rbd && rbd->mapped() &&
                              buffers && buffers->mapped() && rb_count; }
};

inline uint32_t rd32le(const uint8_t *p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}
inline uint16_t rd16le(const uint8_t *p) {
  return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

// Fill the RBD array with each RX buffer's physical address (>>8, 256B-aligned)
// and arm the FH RX channel. Mirrors itlwm iwm_nic_rx_legacy_init.
inline void arm_rx_ring(HwAccess &hw, const RxAliveRing &ring, BringUpLog &log) {
  using namespace regs;
  uint32_t *rbd = reinterpret_cast<uint32_t *>(ring.rbd->va);
  for (size_t i = 0; i < ring.rb_count; ++i) {
    // Use the REAL physical frame for RB i. AWE view pages are VA-contiguous
    // but physically scattered; pa + i*4096 was only correct when the frames
    // happened to be adjacent, which made command replies land in the wrong
    // physical page (intermittent "no reply" on the real 3165).
    const uint64_t pa = ring.buffers->page_pa(i);
    rbd[i] = static_cast<uint32_t>(pa >> 8);
  }
  // Clear the RX status block so stale data cannot be mistaken for a packet.
  std::memset(ring.status->va, 0, dma::kDmaPageBytes);
  std::memset(ring.buffers->va, 0, ring.rb_count * dma::kDmaPageBytes);
  const auto plan = dma::arm_rx(ring.status->pa, ring.rbd->pa);
  for (const auto &w : plan.writes) hw.write32(w.offset, w.value);
  // itlwm iwm_nic_rx_init: tell uCode how many RBs are available. Without
  // this the ALIVE packet lands (early boot) but command replies may not
  // have a buffer to post into. Added alone (no CSR ack / retries) to test
  // whether it removes the intermittent 'no reply' on the real 3165.
  // (RFH_Q0_FRBDCB_WIDX_TRG is a 9000-series MQ register; on the 7000 family
  // 0x1C80 is inside the RSSR block, so it is no longer written.)
  log.add("rx: armed " + std::to_string(ring.rb_count) +
          " RBs (status pa=0x" + [&] { char b[16]; std::snprintf(b, sizeof(b), "%llX",
              static_cast<unsigned long long>(ring.status->pa)); return std::string(b); }() + ")");
}

// Scan the RX buffers for an IWM_ALIVE packet and parse its alive_resp payload.
// RX packet layout inside a 4 KiB RB: [len_n_flags:4][code:1][flags:1][idx:1]
// [qid:1][payload...]; frame length = len_n_flags & 0x3fff, payload len = len-4.
inline bool read_alive_packet(const RxAliveRing &ring, hw::AliveInfo &ai,
                              std::string &error, BringUpLog &log) {
  using namespace regs;
  const uint8_t *st = ring.status->va;
  const uint16_t closed = rd16le(st + 0), finished = rd16le(st + 4);
  for (size_t i = 0; i < ring.rb_count; ++i) {
    const uint8_t *rb = ring.buffers->va + i * dma::kDmaPageBytes;
    const uint32_t lnf = rd32le(rb);
    const uint32_t frame_len = lnf & 0x3FFFu;
    if (frame_len < 8 || frame_len > dma::kDmaPageBytes) continue;
    if (lnf == 0xFFFFFFFFu || (lnf & 0x55550000u) == 0x55550000u) continue;
    const uint8_t code = rb[4];
    if (code != NOTIF_ALIVE) continue;
    const size_t payload_len = frame_len - 4; // minus iwm_cmd_header
    const uint8_t *payload = rb + 8;
    // Log once per distinct packet (the caller polls up to 200 times).
    const uint32_t status_field = rd16le(payload);
    if (log.lines.empty() || log.lines.back().find("IWM_ALIVE in RB") == std::string::npos) {
      log.add("rx: IWM_ALIVE in RB " + std::to_string(i) +
              " frame_len=" + std::to_string(frame_len) +
              " payload=" + std::to_string(payload_len) +
              " status=0x" + [&] { char b[8]; std::snprintf(b, sizeof(b), "%04X", status_field); return std::string(b); }());
      // First 20 payload bytes as hex: lets a real-card log reveal the exact
      // alive_resp version/fields even if parsing needs another tweak.
      std::string hex;
      char hb[4];
      for (size_t k = 0; k < std::min<size_t>(20, payload_len); ++k) {
        std::snprintf(hb, sizeof(hb), "%02X", payload[k]); hex += hb;
      }
      log.add("rx: alive payload[0:20]=" + hex);
    }
    return hw::parse_alive(payload, payload_len, ai, error);
  }
  error = "no IWM_ALIVE packet found in RX buffers (closed_rb=" +
          std::to_string(closed) + ")";
  return false;
}

// iwm_set_hw_ready: assert NIC_READY in HW_IF_CONFIG, wait for the hardware to
// acknowledge it, then tell the uCode the driver is alive via the mailbox.
inline bool set_hw_ready(HwAccess &hw) {
  using namespace regs;
  hw.set_bits(CSR_HW_IF_CONFIG_REG, CSR_HW_IF_CONFIG_REG_BIT_NIC_READY);
  bool ready = false;
  for (unsigned i = 0; i < 5000; ++i) {
    if (hw.read32(CSR_HW_IF_CONFIG_REG) & CSR_HW_IF_CONFIG_REG_BIT_NIC_READY) {
      ready = true; break;
    }
    if ((i % 100) == 0) sleep_us(10);
  }
  if (ready) hw.set_bits(CSR_MBOX_SET_REG, CSR_MBOX_SET_REG_OS_ALIVE);
  return ready;
}

// iwm_prepare_card_hw: the NIC_READY handshake, with itlwm's power-management
// fallback (disable link power mgmt + WAKE_ME) if the first attempt times out.
inline bool prepare_card_hw(HwAccess &hw, BringUpLog &log) {
  using namespace regs;
  if (set_hw_ready(hw)) { log.add("hw: NIC_READY ok (set_hw_ready)"); return true; }
  hw.set_bits(CSR_DBG_LINK_PWR_MGMT_REG, CSR_RESET_LINK_PWR_MGMT_DISABLED);
  sleep_us(1000);
  for (unsigned n = 0; n < 10; ++n) {
    hw.set_bits(CSR_HW_IF_CONFIG_REG, CSR_HW_IF_CONFIG_REG_PREPARE);
    if (set_hw_ready(hw)) { log.add("hw: NIC_READY ok after PREPARE retry"); return true; }
    sleep_us(25000);
  }
  return false;
}

// Minimal apm_init: everything reachable with CSR + PRPH MMIO (no DMA rings).
inline bool apm_init(HwAccess &hw, BringUpLog &log, std::string &error) {
  using namespace regs;
  hw.set_bits(CSR_GIO_CHICKEN_BITS, CSR_GIO_CHICKEN_BITS_DIS_L0S_EXIT_TIMER);
  hw.set_bits(CSR_GIO_CHICKEN_BITS, CSR_GIO_CHICKEN_BITS_L1A_NO_L0S_RX);
  hw.set_bits(CSR_DBG_HPET_MEM_REG, CSR_DBG_HPET_MEM_VAL);
  hw.set_bits(CSR_HW_IF_CONFIG_REG, CSR_HW_IF_CONFIG_HAP_WAKE_L1A);
  hw.set_bits(CSR_GIO_REG, CSR_GIO_REG_L0S_DISABLED);
  log.add("apm: chicken bits + HAP wake + L0S disable written");

  hw.set_bits(CSR_GP_CNTRL, CSR_GP_CNTRL_REG_FLAG_INIT_DONE);
  bool clock = false;
  for (unsigned i = 0; i < 25000; ++i) {
    if (hw.read32(CSR_GP_CNTRL) & CSR_GP_CNTRL_REG_FLAG_MAC_CLOCK_READY) {
      clock = true;
      break;
    }
    if ((i % 1000) == 0) sleep_us(10);
  }
  log.add("apm: after INIT_DONE, CSR_GP_CNTRL=0x" +
          [&] { char b[16]; std::snprintf(b, sizeof(b), "%08X", hw.read32(CSR_GP_CNTRL)); return std::string(b); }());
  if (!clock) {
    error = "MAC_CLOCK_READY timeout after INIT_DONE";
    return false;
  }
  log.add("apm: MAC_CLOCK_READY ok");

  // 7000-series: enable DMA clock and disable L1-Active (under NIC lock).
  if (nic_lock(hw)) {
    write_prph(hw, APMG_CLK_EN_REG, APMG_CLK_VAL_DMA_CLK_RQT);
    nic_unlock(hw);
    sleep_us(20);
    set_bits_prph_locked(hw, APMG_PCIDEV_STT_REG, APMG_PCIDEV_STT_L1_ACT_DIS);
    if (nic_lock(hw)) {
      write_prph(hw, APMG_RTC_INT_STT_REG, APMG_RTC_INT_STT_RFKILL);
      nic_unlock(hw);
    }
    // 7000 power source + early-power-off reset workaround.
    set_bits_mask_prph_locked(hw, APMG_PS_CTRL_REG, APMG_PS_CTRL_PWR_SRC_VMAIN,
                              ~APMG_PS_CTRL_MSK_PWR_SRC);
    set_bits_mask_prph_locked(hw, APMG_PS_CTRL_REG, APMG_PS_CTRL_EARLY_PWR_OFF_RESET_DIS,
                              ~APMG_PS_CTRL_EARLY_PWR_OFF_RESET_DIS);
    log.add("apm: DMA clock enabled, L1-Active disabled (7000-series)");
  } else {
    log.add("apm: WARNING nic_lock failed for DMA-clock step");
  }
  hw.set_bits(CSR_MAC_SHADOW_REG_CTRL, 0x800fffff);
  return true;
}

// CSR_FH_INT_TX_MASK: FH_INT_BIT_TX_CHNL1 | FH_INT_BIT_TX_CHNL0 (Linux csr.h).
constexpr uint32_t kCsrFhIntTxMask = 0x00000003u;

// Upload one firmware section (destination = fws_devoff, payload = the bytes
// after the leading 4-byte offset word), chunked to 128 KiB. `scratch` is one
// locked AWE page-backed buffer; its `pa` is reused for every chunk.
inline bool upload_section(HwAccess &hw, const uint8_t *data, size_t len,
                           uint32_t dst_addr, const dma::DmaBuf &scratch,
                           BringUpLog &log, std::string &error) {
  using namespace regs;
  // itlwm caps a single descriptor at FH_MEM_TB_MAX_LENGTH (128 KiB), but a
  // 3165 typically offers only 8-14 contiguous sub-4GiB pages. Our scratch is
  // one contiguous AWE run, so chunk to min(scratch, TB max) and loop. This is
  // the same shape as itlwm's iwm_firmware_load_sect().
  const size_t chunk_cap = static_cast<size_t>(
      std::min<uint64_t>(scratch.size, FH_MEM_TB_MAX_LENGTH));
  if (chunk_cap == 0) { error = "fw scratch buffer is empty"; return false; }
  const size_t chunk = std::min(chunk_cap, len);
  const uint64_t pa = scratch.pa;
  for (size_t offset = 0; offset < len; offset += chunk) {
    const uint32_t take = static_cast<uint32_t>(std::min<size_t>(chunk, len - offset));
    const uint32_t addr = dst_addr + static_cast<uint32_t>(offset);
    std::memcpy(scratch.va, data + offset, take);

    // Sections at 0x40000..0x57FFF (the AC 3168 has one; the 7265/3165 image
    // has none) need LMPM_CHICK's extended-address bit while they are DMA'd.
    // This is a PRPH write and must hold nic_lock, or it is dropped and the
    // chunk lands in low IRAM, overwriting code (ALIVE 0xDEAD, error 0x1044).
    const bool extended = addr >= FW_MEM_EXTENDED_START && addr <= FW_MEM_EXTENDED_END;
    if (extended) {
      if (!set_bits_prph_locked(hw, LMPM_CHICK, LMPM_CHICK_EXTENDED_ADDR_SPACE)) {
        error = "nic_lock failed setting LMPM_CHICK extended address space";
        return false;
      }
      const uint32_t chick = read_prph_locked(hw, LMPM_CHICK);
      if (offset == 0) {
        char b[96];
        std::snprintf(b, sizeof(b), "fw: extended SRAM window on (LMPM_CHICK=0x%08X)", chick);
        log.add(b);
      }
      if (chick == 0xFFFFFFFFu || (chick & LMPM_CHICK_EXTENDED_ADDR_SPACE) == 0) {
        error = "LMPM_CHICK extended address bit did not stick";
        return false;
      }
    }

    // Ack a stale FH_TX cause so the wait below sees this chunk's completion.
    hw.write32(CSR_INT, CSR_INT_BIT_FH_TX);
    hw.write32(CSR_FH_INT_STATUS, kCsrFhIntTxMask);
    if (!nic_lock(hw)) { error = "nic_lock failed before fw chunk"; return false; }
    hw.write32(FH_TCSR_CHNL_TX_CONFIG_REG(FH_SRVC_CHNL),
               FH_TCSR_TX_CONFIG_REG_VAL_DMA_CHNL_PAUSE);
    hw.write32(FH_SRVC_CHNL_SRAM_ADDR_REG(FH_SRVC_CHNL), addr);
    hw.write32(FH_TFDIB_CTRL0_REG(FH_SRVC_CHNL),
               static_cast<uint32_t>(pa & FH_MEM_TFDIB_DRAM_ADDR_LSB_MSK));
    hw.write32(FH_TFDIB_CTRL1_REG(FH_SRVC_CHNL),
               static_cast<uint32_t>((pa >> 32) << FH_MEM_TFDIB_REG1_ADDR_BITSHIFT) | take);
    hw.write32(FH_TCSR_CHNL_TX_BUF_STS_REG(FH_SRVC_CHNL),
               (1u << FH_TCSR_CHNL_TX_BUF_STS_REG_POS_TB_NUM) |
               (1u << FH_TCSR_CHNL_TX_BUF_STS_REG_POS_TB_IDX) |
               FH_TCSR_CHNL_TX_BUF_STS_REG_VAL_TFDB_VALID);
    hw.write32(FH_TCSR_CHNL_TX_CONFIG_REG(FH_SRVC_CHNL),
               FH_TCSR_TX_CONFIG_REG_VAL_DMA_CHNL_ENABLE |
               FH_TCSR_TX_CONFIG_REG_VAL_DMA_CREDIT_DISABLE |
               FH_TCSR_TX_CONFIG_REG_VAL_CIRQ_HOST_ENDTFD);
    nic_unlock(hw);

    // Poll for completion: TFDB_VALID clears when the FH engine has consumed
    // the buffer. This is exactly what the interrupt handler observes.
    bool done = false;
    for (unsigned i = 0; i < 200000; ++i) {
      const uint32_t st = hw.read32(FH_TCSR_CHNL_TX_BUF_STS_REG(FH_SRVC_CHNL));
      if ((st & FH_TCSR_CHNL_TX_BUF_STS_REG_VAL_TFDB_VALID) == 0) { done = true; break; }
      if ((i % 1000) == 0) sleep_us(10);
    }
    if (!done) {
      error = "fw chunk timeout at dst=0x" + std::to_string(addr);
      return false;
    }
    // TFDB_VALID clears when the FH has fetched the descriptor, not when the
    // bytes are in SRAM. Linux (iwl_pcie_load_firmware_chunk) waits for the
    // FH_TX interrupt cause ("ucode_write_complete") before the next chunk or
    // before LMPM_CHICK is switched back; do the same by polling CSR_INT.
    bool fh_tx = false;
    for (unsigned i = 0; i < 200000; ++i) {
      if (hw.read32(CSR_INT) & CSR_INT_BIT_FH_TX) { fh_tx = true; break; }
      if ((i % 1000) == 0) sleep_us(10);
    }
    if (fh_tx) {
      hw.write32(CSR_INT, CSR_INT_BIT_FH_TX);
      hw.write32(CSR_FH_INT_STATUS, kCsrFhIntTxMask);
    } else if (offset == 0) {
      log.add("fw: WARNING no FH_TX completion for chunk at 0x" +
              [&] { char b[16]; std::snprintf(b, sizeof(b), "%06X", addr); return std::string(b); }());
    }
    log.add("fw: chunk dst=0x" + [&] { char b[16]; std::snprintf(b, sizeof(b), "%06X", addr); return std::string(b); }() +
            " len=" + std::to_string(take) + " ok");

    if (extended && !clear_bits_prph_locked(hw, LMPM_CHICK, LMPM_CHICK_EXTENDED_ADDR_SPACE)) {
      error = "nic_lock failed clearing LMPM_CHICK extended address space";
      return false;
    }
  }
  return true;
}

// Read back a few dwords at the start, middle and end of an uploaded section
// through the HBUS memory window and compare them with the file. Diagnostic
// only: it proves (or disproves) that the FH DMA put the image where the
// ucode expects it, including the 0x40000 extended window on the AC 3168.
inline void verify_section(HwAccess &hw, const uint8_t *data, size_t len,
                           uint32_t dst, BringUpLog &log) {
  using namespace regs;
  if (len < 64) return;
  const size_t probes[3] = {0, (len / 2) & ~static_cast<size_t>(3), (len - 16) & ~static_cast<size_t>(3)};
  const bool extended = dst >= FW_MEM_EXTENDED_START && dst <= FW_MEM_EXTENDED_END;
  if (extended && !set_bits_prph_locked(hw, LMPM_CHICK, LMPM_CHICK_EXTENDED_ADDR_SPACE)) {
    log.add("fw-verify: cannot open the extended window");
    return;
  }
  unsigned bad = 0;
  std::string first_bad;
  if (nic_lock(hw)) {
    for (size_t p : probes) {
      hw.write32(HBUS_TARG_MEM_RADDR, dst + static_cast<uint32_t>(p));
      for (size_t k = 0; k < 4; ++k) {
        const uint32_t got = hw.read32(HBUS_TARG_MEM_RDAT);
        uint32_t want = 0;
        std::memcpy(&want, data + p + k * 4, 4);
        if (got != want) {
          if (!bad) {
            char b[96];
            std::snprintf(b, sizeof(b), " first at 0x%06X: card 0x%08X file 0x%08X",
                          static_cast<unsigned>(dst + p + k * 4), got, want);
            first_bad = b;
          }
          ++bad;
        }
      }
    }
    nic_unlock(hw);
  } else {
    log.add("fw-verify: nic_lock failed");
  }
  if (extended) clear_bits_prph_locked(hw, LMPM_CHICK, LMPM_CHICK_EXTENDED_ADDR_SPACE);
  char b[96];
  std::snprintf(b, sizeof(b), "fw-verify: devoff=0x%06X %s (%u/12 dwords differ)",
                dst, bad ? "MISMATCH" : "ok", bad);
  log.add(std::string(b) + first_bad);
}

// Linux iwl-fw-file.h: section offsets that mark a boundary, never SRAM.
constexpr uint32_t kCpu1Cpu2SeparatorSection = 0xFFFFCCCCu;
constexpr uint32_t kPagingSeparatorSection = 0xAAAABBBBu;
inline bool is_separator_section(uint32_t devoff) {
  return devoff == kCpu1Cpu2SeparatorSection || devoff == kPagingSeparatorSection;
}

// Upload exactly one ucode image (INIT or REGULAR). Both images share the same
// destination addresses in this firmware container, but the card may only run
// one at a time; itlwm starts hardware once per image.
inline bool upload_ucode(HwAccess &hw, const FwImage &image, UcodeType type,
                         const dma::DmaBuf &scratch, BringUpLog &log,
                         std::string &error) {
  size_t uploaded = 0;
  bool past_separator = false;
  for (const auto &t : image.tlvs) {
    const bool sec_rt = t.type == static_cast<uint32_t>(UcodeTlv::SecRt);
    const bool sec_init = t.type == static_cast<uint32_t>(UcodeTlv::SecInit);
    if (!sec_rt && !sec_init) continue;
    if (type == UcodeType::Init && !sec_init) continue;
    if (type == UcodeType::Regular && !sec_rt) continue;
    if (t.length < 4 || t.payload == nullptr) continue;
    uint32_t dst = 0;
    std::memcpy(&dst, t.payload, 4);
    const uint8_t *body = reinterpret_cast<const uint8_t *>(t.payload) + 4;
    const size_t body_len = t.length - 4;
    // Marker sections are not code: Linux iwl_pcie_load_cpu_sections() stops
    // at CPU1_CPU2_SEPARATOR_SECTION / PAGING_SEPARATOR_SECTION. The AC 3168
    // image (iwm-3168-29) ends its INIT and RT images with a 32-byte
    // 0xFFFFCCCC marker; DMA-ing it to the card made the INIT ucode answer
    // ALIVE with status 0xDEAD. A single-CPU 7000-series part runs only the
    // CPU1 sections, so everything after the marker is skipped too.
    if (is_separator_section(dst)) {
      if (!past_separator)
        log.add(std::string("fw: ") + (sec_rt ? "SEC_RT" : "SEC_INIT") +
                " separator 0x" + [&] { char b[16]; std::snprintf(b, sizeof(b), "%08X", dst); return std::string(b); }() +
                " skipped (CPU1 sections end here)");
      past_separator = true;
      continue;
    }
    if (past_separator) {
      log.add(std::string("fw: ") + (sec_rt ? "SEC_RT" : "SEC_INIT") +
              " section after separator skipped (CPU2, single-CPU part)");
      continue;
    }
    log.add(std::string("fw: ") + (sec_rt ? "SEC_RT" : "SEC_INIT") +
            " devoff=0x" + [&] { char b[16]; std::snprintf(b, sizeof(b), "%06X", dst); return std::string(b); }() +
            " bytes=" + std::to_string(body_len));
    if (!upload_section(hw, body, body_len, dst, scratch, log, error))
      return false;
    verify_section(hw, body, body_len, dst, log);
    uploaded += body_len;
  }
  if (!uploaded) {
    error = type == UcodeType::Init ? "no SEC_INIT section uploaded"
                                    : "no SEC_RT/SEC_INIT section uploaded";
    return false;
  }
  return true;
}

// iwm_start_hw: NIC_READY handshake, full SW reset, then apm_init. Called
// once for the INIT image and again after iwm_stop_device for the REGULAR
// image (itlwm iwm_init_hw does exactly this).
inline bool start_hw(HwAccess &hw, BringUpLog &log, std::string &error,
                     uint64_t cmd_ring_pa = 0, uint64_t kw_pa = 0) {
  using namespace regs;
  hw.write32(CSR_INT, 0xFFFFFFFF);
  hw.clear_bits(CSR_RESET, CSR_RESET_REG_FLAG_STOP_MASTER);
  log.add("init: CSR_INT acked, master stopped");
  sleep_us(50);
  if (!prepare_card_hw(hw, log)) {
    error = "prepare_card_hw: NIC_READY timeout";
    return false;
  }
  hw.write32(CSR_RESET, CSR_RESET_REG_FLAG_SW_RESET);
  sleep_us(5000);
  log.add("hw: CSR_RESET SW_RESET issued");
  if (!apm_init(hw, log, error)) return false;
  // iwm_nic_tx_init / iwl_pcie_tx_init: deactivate the scheduler and give the
  // FH its keep-warm page before any ucode runs. The KW address was never
  // programmed, leaving the FH pointed at physical 0.
  if (nic_lock(hw)) {
    write_prph(hw, SCD_TXFACT, 0);
    nic_unlock(hw);
  }
  const bool fh_locked = nic_lock(hw); // iwm_nic_tx_init writes KW/CBBC locked
  if (kw_pa) {
    hw.write32(FH_KW_MEM_ADDR_REG, static_cast<uint32_t>(kw_pa >> 4));
    char b[64];
    std::snprintf(b, sizeof(b), "nic: keep-warm page KW=0x%08X", static_cast<uint32_t>(kw_pa >> 4));
    log.add(b);
  }
  if (cmd_ring_pa) {
    hw.write32(FH_MEM_CBBC_QUEUE(g_cmd_queue),
               static_cast<uint32_t>((cmd_ring_pa >> 8) & 0x0FFFFFFFu));
    log.add("nic: command queue " + std::to_string(g_cmd_queue) + " CBBC=0x" +
            [&] { char b[16]; std::snprintf(b, sizeof(b), "%08X",
                  static_cast<uint32_t>((cmd_ring_pa >> 8) & 0x0FFFFFFFu)); return std::string(b); }());
  }
  if (fh_locked) nic_unlock(hw);
  if (set_bits_prph_locked(hw, SCD_GP_CTRL,
                           SCD_GP_CTRL_AUTO_ACTIVE_MODE | SCD_GP_CTRL_ENABLE_31_QUEUES)) {
    char b[64];
    std::snprintf(b, sizeof(b), "nic: SCD_GP_CTRL=0x%08X", read_prph_locked(hw, SCD_GP_CTRL));
    log.add(b);
  }
  return true;
}

// iwm_stop_device (minimal): quiesce DMA/SCD, drop the bus-master clock and
// reset the embedded processor so the next iwm_start_hw boots the other image
// from a clean state.
inline void stop_device(HwAccess &hw, BringUpLog &log) {
  using namespace regs;
  hw.write32(CSR_INT_MASK, 0);
  hw.write32(CSR_INT, 0xFFFFFFFF);
  if (nic_lock(hw)) {
    write_prph(hw, SCD_TXFACT, 0);
    for (unsigned ch = 0; ch < FH_TCSR_CHNL_NUM; ++ch)
      hw.write32(FH_TCSR_CHNL_TX_CONFIG_REG(ch), 0);
    nic_unlock(hw);
  }
  hw.write32(FH_MEM_RCSR_CHNL0_CONFIG_REG, 0);
  if (nic_lock(hw)) {
    write_prph(hw, APMG_CLK_DIS_REG, APMG_CLK_VAL_DMA_CLK_RQT);
    nic_unlock(hw);
    sleep_us(5);
  }
  hw.clear_bits(CSR_GP_CNTRL, CSR_GP_CNTRL_REG_FLAG_MAC_ACCESS_REQ);
  hw.write32(CSR_RESET, CSR_RESET_REG_FLAG_SW_RESET);
  sleep_us(5000);
  log.add("hw: stop_device issued (DMA off, processor reset)");
}

// Configure an AC TX queue with only PRPH/SRAM writes (itlwm
// iwm_enable_ac_txq). Used for the AUX queue before adding the aux station.
inline void enable_ac_txq(HwAccess &hw, uint32_t sched_base, unsigned qid,
                          unsigned fifo, BringUpLog &log) {
  using namespace regs;
  if (!nic_lock(hw)) return;
  hw.write32(HBUS_TARG_WRPTR, (qid << 8) | 0);
  write_prph(hw, SCD_QUEUE_STATUS_BITS(qid),
             (0u << SCD_QUEUE_STTS_POS_ACTIVE) |
             (1u << SCD_QUEUE_STTS_POS_SCD_ACT_EN));
  clear_bits_prph(hw, SCD_AGGR_SEL, (1u << qid));
  write_prph(hw, SCD_QUEUE_RDPTR(qid), 0);
  write_mem_nolock(hw, sched_base + SCD_CONTEXT_QUEUE_OFFSET(qid), nullptr, 1);
  const uint32_t ctx2 =
      ((SCD_FRAME_LIMIT << SCD_QUEUE_CTX_REG2_WIN_SIZE_POS) & SCD_QUEUE_CTX_REG2_WIN_SIZE_MSK) |
      ((SCD_FRAME_LIMIT << SCD_QUEUE_CTX_REG2_FRAME_LIMIT_POS) & SCD_QUEUE_CTX_REG2_FRAME_LIMIT_MSK);
  write_mem_nolock(hw, sched_base + SCD_CONTEXT_QUEUE_OFFSET(qid) + 4, &ctx2, 1);
  write_prph(hw, SCD_QUEUE_STATUS_BITS(qid),
             (1u << SCD_QUEUE_STTS_POS_ACTIVE) |
             (fifo << SCD_QUEUE_STTS_POS_TXF) |
             (1u << SCD_QUEUE_STTS_POS_WSL) |
             SCD_QUEUE_STTS_MSK);
  nic_unlock(hw);
  log.add("post: AC queue " + std::to_string(qid) + " enabled (fifo=" +
          std::to_string(fifo) + ")");
}

// iwm_nic_config / Linux iwl_mvm_nic_config: tell the hardware which MAC
// step/dash (from CSR_HW_REV) and which radio type/step/dash (from the
// firmware's PHY_SKU TLV) it is, before any ucode runs. Without it the 3168's
// INIT ucode came up with ALIVE status 0xDEAD. Pre-8000 families also set
// RADIO_SI (Linux keeps it for 7000: clearing it broke 7260 tests).
inline void nic_config(HwAccess &hw, uint32_t phy_config, BringUpLog &log) {
  using namespace regs;
  const uint32_t hw_rev = hw.read32(CSR_HW_REV);
  const uint32_t mac_step = (hw_rev & 0xCu) >> 2;          // CSR_HW_REV_STEP
  const uint32_t mac_dash = hw_rev & 0x3u;                 // CSR_HW_REV_DASH
  const uint32_t radio_type = phy_config & 0x3u;           // FW_PHY_CFG_RADIO_TYPE
  const uint32_t radio_step = (phy_config >> 2) & 0x3u;    // FW_PHY_CFG_RADIO_STEP
  const uint32_t radio_dash = (phy_config >> 4) & 0x3u;    // FW_PHY_CFG_RADIO_DASH
  uint32_t val = (mac_step << 2) | (mac_dash << 0) | (radio_type << 10) |
                 (radio_step << 14) | (radio_dash << 12) |
                 0x00000200u;                              // BIT_RADIO_SI
  const uint32_t mask = 0x00000003u /*MAC_DASH*/ | 0x0000000Cu /*MAC_STEP*/ |
                        0x00000C00u /*PHY_TYPE*/ | 0x00003000u /*PHY_DASH*/ |
                        0x0000C000u /*PHY_STEP*/ | 0x00000100u /*MAC_SI*/ |
                        0x00000200u /*RADIO_SI*/;
  const uint32_t before = hw.read32(CSR_HW_IF_CONFIG_REG);
  hw.write32(CSR_HW_IF_CONFIG_REG, (before & ~mask) | val);
  char b[160];
  std::snprintf(b, sizeof(b),
                "nic: config hw_rev=0x%08X phy_config=0x%08X radio %u/%u/%u "
                "HW_IF_CONFIG 0x%08X -> 0x%08X",
                hw_rev, phy_config, radio_type, radio_step, radio_dash, before,
                hw.read32(CSR_HW_IF_CONFIG_REG));
  log.add(b);
}

// After an ALIVE with status 0xDEAD the ucode has written its error table
// (iwm_error_event_table) to SRAM; dump the head of it so a real-card log
// names the assert (error_id, pc, blink/ilink, data1..3).
inline void dump_error_table(HwAccess &hw, uint32_t table, BringUpLog &log) {
  using namespace regs;
  if (table == 0 || table == 0xFFFFFFFFu) {
    log.add("fw-error: no error table pointer in ALIVE");
    return;
  }
  if (!nic_lock(hw)) {
    log.add("fw-error: nic_lock failed; cannot read error table");
    return;
  }
  hw.write32(HBUS_TARG_MEM_RADDR, table);
  uint32_t w[24];
  for (auto &x : w) x = hw.read32(HBUS_TARG_MEM_RDAT);
  nic_unlock(hw);
  static const char *const names[24] = {
      "valid", "error_id", "pc", "blink1", "blink2", "ilink1", "ilink2",
      "data1", "data2", "data3", "bcon_time", "tsf_low", "tsf_hi", "gp1",
      "gp2", "gp3", "ucode_ver", "hw_ver", "brd_ver", "log_pc", "frame_ptr",
      "stack_ptr", "hcmd", "isr0"};
  char b[64];
  std::snprintf(b, sizeof(b), "fw-error: table at 0x%08X", table);
  log.add(b);
  for (size_t i = 0; i < 24; ++i) {
    std::snprintf(b, sizeof(b), "fw-error:   %-10s 0x%08X", names[i], w[i]);
    log.add(b);
  }
}

// Load one ucode image and wait for its ALIVE notification. start_hw() must
// have been called immediately before (except when continuing after an already
// started card, which is never done here).
inline Result load_ucode_wait_alive(HwAccess &hw, const FwImage &image,
                                    UcodeType type,
                                    const dma::DmaBuf &scratch,
                                    const RxAliveRing *rx_ring,
                                    BringUpLog &log, std::string &error) {
  using namespace regs;
  Result r;
  error = r.error;

  // iwm_start_fw preamble: clear rfkill/CMD_BLOCKED handshake, enable the
  // firmware-load interrupt (FH_TX only) while the image is copied.
  hw.write32(CSR_INT, 0xFFFFFFFF);
  hw.write32(CSR_UCODE_DRV_GP1_CLR, CSR_UCODE_SW_BIT_RFKILL);
  hw.write32(CSR_UCODE_DRV_GP1_CLR, CSR_UCODE_DRV_GP1_CMD_BLOCKED);
  hw.write32(CSR_INT, 0xFFFFFFFF);
  hw.write32(CSR_INT_MASK, CSR_INT_BIT_FH_TX);
  hw.write32(CSR_UCODE_DRV_GP1_CLR, CSR_UCODE_SW_BIT_RFKILL);
  hw.write32(CSR_UCODE_DRV_GP1_CLR, CSR_UCODE_SW_BIT_RFKILL);
  log.add("start_fw: rfkill bits cleared, fwload interrupt enabled");
  nic_config(hw, image.phy_config, log); // iwm_nic_init -> iwm_nic_config

  if (!upload_ucode(hw, image, type, scratch, log, error)) {
    r.stage = Result::Failed; return r;
  }
  r.stage = Result::FwLoaded;

  // iwm_enable_interrupts: the ALIVE cause is masked out during fwload.
  hw.write8(CSR_INT_COALESCING, HOST_INT_TIMEOUT_DEF);
  hw.write32(CSR_INT, 0xFFFFFFFF);
  hw.write32(CSR_INT_MASK, CSR_INI_SET_MASK);
  log.add("fw: interrupts enabled (CSR_INT_MASK=0x" +
          [&] { char b[16]; std::snprintf(b, sizeof(b), "%08X", CSR_INI_SET_MASK); return std::string(b); }() + ")");

  if (rx_ring && rx_ring->ready()) arm_rx_ring(hw, *rx_ring, log);
  else log.add("rx: no RX ring supplied; ALIVE response cannot be parsed");

  hw.write32(CSR_RESET, 0);
  log.add("fw: CSR_RESET released (ucode start)");
  sleep_us(1000);

  bool alive = false;
  for (unsigned i = 0; i < 50000; ++i) {
    if (hw.read32(CSR_INT) & CSR_INT_BIT_ALIVE) { alive = true; break; }
    if ((i % 1000) == 0) sleep_us(10);
  }
  char gp[16]; std::snprintf(gp, sizeof(gp), "%08X", hw.read32(CSR_GP_CNTRL));
  log.add(std::string("alive: CSR_INT=0x") + [&] { char b[16]; std::snprintf(b, sizeof(b), "%08X", hw.read32(CSR_INT)); return std::string(b); }() +
          " CSR_GP_CNTRL=0x" + gp);
  if (!alive) {
    error = "ALIVE interrupt timeout after firmware load";
    r.stage = Result::Failed; return r;
  }
  r.stage = Result::Alive;

  hw::AliveInfo ai;
  if (rx_ring && rx_ring->ready()) {
    bool got = false;
    for (unsigned p = 0; p < 200 && !got; ++p) {
      ai = hw::AliveInfo{};
      got = read_alive_packet(*rx_ring, ai, error, log);
      if (!got && ai.status != 0) break; // a parsed ALIVE that is not 0xCAFE: final
      if (!got) sleep_us(500);
    }
    if (!got) {
      if (ai.status != 0) {
        char b[96];
        std::snprintf(b, sizeof(b), "ucode ALIVE status 0x%04X (not 0xCAFE), error table 0x%08X",
                      ai.status, ai.error_event_table_ptr);
        error = b;
        dump_error_table(hw, ai.error_event_table_ptr, log);
      }
      r.error = error;
      r.stage = Result::Alive; return r;
    }
  } else {
    uint8_t raw[44] = {};
    if (!hw.read_sram(regs::ALIVE_OFF, raw, sizeof(raw))) {
      error = "cannot read alive response from SRAM window";
      r.stage = Result::Failed; return r;
    }
    if (!hw::parse_alive(raw, sizeof(raw), ai, error)) {
      r.stage = Result::Failed; return r;
    }
  }
  r.sched_base = ai.scd_base_ptr;
  r.error_table = ai.error_event_table_ptr;
  log.add("ready: alive status=0xCAFE api=" + std::to_string(ai.api_major) + "." +
          std::to_string(ai.api_minor) + " scd=0x" +
          [&] { char b[16]; std::snprintf(b, sizeof(b), "%08X", ai.scd_base_ptr); return std::string(b); }());
  r.stage = Result::Ready;
  return r;
}

// Top-level staged bring-up. `scratch` must be a locked, mapped DMA buffer of
// at least FH_MEM_TB_MAX_LENGTH bytes supplied by the caller (AWE pool).
// `type` selects INIT (stage 1), REGULAR (stage 2) or both (legacy one-shot).
inline Result bring_up(HwAccess &hw, const FwImage &image,
                       const dma::DmaBuf &scratch,
                       const RxAliveRing *rx_ring = nullptr,
                       uint64_t cmd_ring_pa = 0,
                       UcodeType type = UcodeType::All,
                       uint64_t kw_pa = 0) {
  Result r;
  BringUpLog &log = r.log;
  if (!start_hw(hw, log, r.error, cmd_ring_pa, kw_pa)) {
    r.stage = Result::Failed;
    return r;
  }
  r.stage = Result::ApmDone;
  Result loaded = load_ucode_wait_alive(hw, image, type, scratch, rx_ring,
                                        log, r.error);
  r.stage = loaded.stage;
  r.sched_base = loaded.sched_base;
  r.error_table = loaded.error_table;
  // load_ucode_wait_alive reports through the r.error reference; only take
  // loaded.error when it carries text, or the reason is wiped to "".
  if (!loaded.error.empty()) r.error = loaded.error;
  return r;
}

// Post-ALIVE scheduler/DMA setup, ported from itlwm iwm_post_alive +
// iwm_enable_ac_txq (7000-series). `sched_base` is alive_resp.scd_base_ptr;
// `sched_dma` is a caller-supplied, 1 KiB-aligned, locked host-DMA buffer used
// as the SCD ring base. ICT (interrupt coalescing table) is intentionally NOT
// enabled: our regproxy is a polling client and switching the card to ICT
// delivery would stop CSR_INT from reflecting RX/ALIVE causes.
inline bool post_alive(HwAccess &hw, uint32_t sched_base,
                       const dma::DmaBuf &sched_dma, BringUpLog &log,
                       std::string &error) {
  using namespace regs;

  // 1. Read the SCD SRAM base reported in PRPH (diagnostic) and release the
  //    scheduler from any prior ICT/command state.
  if (!nic_lock(hw)) { error = "post_alive: nic_lock failed at entry"; return false; }
  const uint32_t scd_sram = read_prph(hw, SCD_SRAM_BASE_ADDR);
  log.add("post: SCD_SRAM_BASE_ADDR=0x" +
          [&] { char b[16]; std::snprintf(b, sizeof(b), "%08X", scd_sram); return std::string(b); }() +
          " sched_base=0x" +
          [&] { char b[16]; std::snprintf(b, sizeof(b), "%08X", sched_base); return std::string(b); }());

  // 2. Clear the TX scheduler context SRAM (SCD_CONTEXT_MEM..TRANS_TBL end).
  if (sched_base == 0) { nic_unlock(hw); error = "post_alive: sched_base is zero"; return false; }
  write_mem_nolock(hw, sched_base + SCD_CONTEXT_MEM_LOWER_BOUND,
                   nullptr, SCD_CONTEXT_WORDS);
  log.add("post: cleared " + std::to_string(SCD_CONTEXT_WORDS) +
          " SCD context dwords at sched_base+0x600");

  // 3. Point the scheduler at the host-DRAM ring base (1 KiB aligned) and
  //    disable chain extension, exactly like iwm_post_alive.
  write_prph(hw, SCD_DRAM_BASE_ADDR, static_cast<uint32_t>(sched_dma.pa >> 10));
  write_prph(hw, SCD_CHAINEXT_EN, 0);
  log.add("post: SCD_DRAM_BASE_ADDR=0x" +
          [&] { char b[16]; std::snprintf(b, sizeof(b), "%08X",
                static_cast<uint32_t>(sched_dma.pa >> 10)); return std::string(b); }());

  // 4. iwm_enable_ac_txq(cmdqid=9, TX_FIFO_CMD=7): deactivate, clear aggregation,
  //    reset RDPTR/context, set window+frame limit, then activate the queue.
  const unsigned q = g_cmd_queue;
  hw.write32(HBUS_TARG_WRPTR, (q << 8) | 0);
  write_prph(hw, SCD_QUEUE_STATUS_BITS(q),
             (0u << SCD_QUEUE_STTS_POS_ACTIVE) |
             (1u << SCD_QUEUE_STTS_POS_SCD_ACT_EN));
  clear_bits_prph(hw, SCD_AGGR_SEL, (1u << q));
  write_prph(hw, SCD_QUEUE_RDPTR(q), 0);
  write_mem_nolock(hw, sched_base + SCD_CONTEXT_QUEUE_OFFSET(q), nullptr, 1);
  const uint32_t ctx2 =
      ((SCD_FRAME_LIMIT << SCD_QUEUE_CTX_REG2_WIN_SIZE_POS) & SCD_QUEUE_CTX_REG2_WIN_SIZE_MSK) |
      ((SCD_FRAME_LIMIT << SCD_QUEUE_CTX_REG2_FRAME_LIMIT_POS) & SCD_QUEUE_CTX_REG2_FRAME_LIMIT_MSK);
  write_mem_nolock(hw, sched_base + SCD_CONTEXT_QUEUE_OFFSET(q) + 4, &ctx2, 1);
  write_prph(hw, SCD_QUEUE_STATUS_BITS(q),
             (1u << SCD_QUEUE_STTS_POS_ACTIVE) |
             (TX_FIFO_CMD << SCD_QUEUE_STTS_POS_TXF) |
             (1u << SCD_QUEUE_STTS_POS_WSL) |
             SCD_QUEUE_STTS_MSK);
  set_bits_prph(hw, SCD_EN_CTRL, (1u << q));
  log.add("post: command queue " + std::to_string(q) +
          " enabled (fifo=" + std::to_string(TX_FIFO_CMD) + ")");

  // 5. Activate the scheduler and enable all FH DMA channels with credit.
  write_prph(hw, SCD_TXFACT, 0xFF);
  for (unsigned ch = 0; ch < FH_TCSR_CHNL_NUM; ++ch) {
    hw.write32(FH_TCSR_CHNL_TX_CONFIG_REG(ch),
               FH_TCSR_TX_CONFIG_REG_VAL_DMA_CHNL_ENABLE |
               FH_TCSR_TX_CONFIG_REG_VAL_DMA_CREDIT_ENABLE);
  }
  hw.set_bits(FH_TX_CHICKEN_BITS_REG, FH_TX_CHICKEN_BITS_SCD_AUTO_RETRY_EN);
  nic_unlock(hw);
  log.add("post: SCD_TXFACT=0xFF, " + std::to_string(FH_TCSR_CHNL_NUM) +
          " DMA channels enabled, SCD auto-retry set");

  // 6. 7000-series: enable L1-Active (clear the L1_ACT_DIS bit we set in apm).
  clear_bits_prph_locked(hw, APMG_PCIDEV_STT_REG, APMG_PCIDEV_STT_L1_ACT_DIS);
  log.add("post: L1-Active enabled (7000-series)");

  error.clear();
  return true;
}

} // namespace iwm::fwload
