// SPDX-License-Identifier: GPL-2.0-only
/* Minimal PCI BAR0 / FH-register map for the Intel 7000-series (3165/3168).
 *
 * Values mirror itlwm's if_iwmreg.h. Stage 3 uses the identity/CSR and
 * FH-control offsets to probe a card and lay out the (still unimplemented)
 * DMA queues; nothing here touches hardware unless a real IwmPciDevice is
 * opened, which the scaffold never does.
 */
#pragma once

#include <cstdint>

namespace iwm::regs {

// PCI configuration.
constexpr uint16_t kPciVendorIntel = 0x8086;
constexpr uint16_t kDevice3165 = 0x3165;
constexpr uint16_t kDevice3168 = 0x3168;
constexpr uint16_t kDevice7265 = 0x7265;

// CSR (BAR0) registers.
constexpr uint32_t CSR_HW_IF_CONFIG_REG = 0x00048;
constexpr uint32_t CSR_HW_REV_REG = 0x00060;
constexpr uint32_t CSR_INT_COALESCING = 0x00064;
constexpr uint32_t CSR_INT = 0x000C0;
constexpr uint32_t CSR_INT_MASK = 0x000C4;
constexpr uint32_t CSR_FH_INT_STATUS = 0x000C8;
constexpr uint32_t CSR_INT_STAT = 0x000D0;
constexpr uint32_t CSR_GPIO_IN = 0x000D4;
constexpr uint32_t CSR_RESET = 0x000E0;
constexpr uint32_t CSR_LED_REG = 0x000E8;
constexpr uint32_t CSR_DRAM_INIT_TBL_PTR = 0x00100;

// Host interface / firmware alive. Alive and ready are written by the card
// into shared memory (not a single CSR), these addresses are the anchors.
constexpr uint32_t IWM_ALIVE_TIMESTAMP = 0x0000;
constexpr uint32_t FH_MEM_EE_CHICKEN = 0x02334;
constexpr uint32_t FH_MEM_RCSR_CHNL0_CONFIG_REG = 0x03110;
constexpr uint32_t FH_MEM_RSSR_RX_STATUS_REG = 0x032C4;
constexpr uint32_t FH_MEM_RSSR_CHNL0_RX_STATUS_CHNL_IDLE = 0x01000000;

// FH DMA channel registers. 7000-series has 8 channels; channel 0 is the
// command queue, 1..7 are the TX/RX data queues. Each channel's base is
// FH_MEM_CPUPERIOD_SEL-style; the stride below is the standard 0x100 lag.
constexpr unsigned kFhChannelCount = 8;
constexpr uint32_t FH_CHNL0_BASE = 0x03000;
constexpr uint32_t FH_CHNL_STRIDE = 0x00100;

constexpr uint32_t FH_CHNL_CFG_OFFSET(unsigned ch) {
  return FH_CHNL0_BASE + ch * FH_CHNL_STRIDE;
}

// Shared-memory targets used by the alive/ready handshake.
constexpr uint32_t IWM_ALIVE_OFF = 0x0000;
constexpr uint32_t IWM_READY_OFF = 0x0040;
constexpr uint32_t IWM_ERROR_EVENT_TABLE_OFF = 0x0900;

// Reset / init control bits.
constexpr uint32_t CSR_RESET_REG_FLAG_MASTER_DISABLED = 0x00000004;
constexpr uint32_t CSR_RESET_REG_FLAG_STOP_MASTER = 0x00000040;
constexpr uint32_t CSR_RESET_REG_FLAG_SW_RESET = 0x00000800;

inline const char *device_name(uint16_t device_id) {
  switch (device_id) {
  case kDevice3165: return "Intel Wireless-AC 3165 (7265D)";
  case kDevice3168: return "Intel Wireless-AC 3168";
  case kDevice7265: return "Intel Wireless-N 7265";
  default: return "unknown Intel 7000-series";
  }
}

inline bool supported_device(uint16_t device_id) {
  return device_id == kDevice3165 || device_id == kDevice3168 ||
         device_id == kDevice7265;
}

} // namespace iwm::regs
