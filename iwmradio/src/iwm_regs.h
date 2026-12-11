// SPDX-License-Identifier: GPL-2.0-only
/* PCI BAR0 / FH-register map for the Intel 7000-series (3165/3168/7265).
 *
 * Values mirror itlwm's if_iwmreg.h (commit 96ff71e) verbatim. Stage 3 used
 * a handful of iwx/AX200 (22000-series) offsets by mistake -- e.g. it had
 * CSR_HW_IF_CONFIG_REG=0x048 and CSR_INT=0x0C0. On 7000-series those are
 * CSR_GP_UCODE_REG and CSR_INT_STAT respectively. Phase 4 corrects them.
 *
 * These are constants only: nothing here touches hardware. A real device
 * port uses them through HwAccess (iwm_hw.h), which the scaffold never
 * opens against a physical card.
 */
#pragma once

#include <cstdint>

namespace iwm::regs {

// PCI configuration.
constexpr uint16_t kPciVendorIntel = 0x8086;
constexpr uint16_t kDevice3165 = 0x3165;
// The AC 3168 enumerates as 8086:24FB (there is no PCI device 0x3168);
// itlwm/OpenBSD: PCI_PRODUCT_INTEL_WL_3168_1, Linux iwlwifi: {0x24FB, ...}.
constexpr uint16_t kDevice3168 = 0x24FB;
constexpr uint16_t kDevice7265 = 0x7265;

// ---- CSR (BAR0) registers -- 7000-series offsets (IWM_CSR_*) ----
constexpr uint32_t CSR_HW_IF_CONFIG_REG = 0x000;   // hardware interface config
constexpr uint32_t CSR_INT_COALESCING   = 0x004;   // interrupt coalescing, 32-us units
constexpr uint32_t CSR_INT              = 0x008;   // host interrupt status / ack
constexpr uint32_t CSR_INT_MASK         = 0x00C;   // host interrupt enable
constexpr uint32_t CSR_FH_INT_STATUS    = 0x010;   // bus-master interrupt status
constexpr uint32_t CSR_GPIO_IN          = 0x018;   // external chip pins
constexpr uint32_t CSR_RESET            = 0x020;   // bus-master enable, NMI, etc.
constexpr uint32_t CSR_GP_CNTRL         = 0x024;   // RFKILL / MAC clock / access
constexpr uint32_t CSR_HW_REV           = 0x028;   // silicon revision
constexpr uint32_t CSR_EEPROM_REG       = 0x02C;
constexpr uint32_t CSR_OTP_GP_REG       = 0x034;
constexpr uint32_t CSR_GP_UCODE_REG     = 0x048;   // (Stage 3 called this HW_IF_CONFIG)
constexpr uint32_t CSR_UCODE_DRV_GP1    = 0x054;
constexpr uint32_t CSR_MBOX_SET_REG     = 0x088;   // driver -> uCode mailbox
constexpr uint32_t CSR_LED_REG          = 0x094;
constexpr uint32_t CSR_DRAM_INT_TBL_REG = 0x0A0;   // DRAM interrupt table (alive anchor)

// CSR bit fields used by the bring-up handshake. Values are 7000-series
// (if_iwmreg.h, commit 96ff71e); Stage 3-5 had several wrong shifts.
constexpr uint32_t CSR_INT_BIT_ALIVE       = 1u << 0;  // uCode is alive
constexpr uint32_t CSR_INT_BIT_WAKEUP      = 1u << 1;
constexpr uint32_t CSR_INT_BIT_SW_RX       = 1u << 3;  // Rx, command responses
constexpr uint32_t CSR_INT_BIT_RF_KILL     = 1u << 7;
constexpr uint32_t CSR_INT_BIT_SW_ERR      = 1u << 25; // was wrongly 1<<11
constexpr uint32_t CSR_INT_BIT_FH_TX       = 1u << 27; // was wrongly 1<<7
constexpr uint32_t CSR_INT_BIT_RX_PERIODIC = 1u << 28;
constexpr uint32_t CSR_INT_BIT_HW_ERR      = 1u << 29; // was wrongly 1<<9
constexpr uint32_t CSR_INT_BIT_FH_RX       = 1u << 31; // was wrongly 1<<3
// IWM_CSR_INI_SET_MASK: the full interrupt mask written by iwm_enable_interrupts
// after firmware upload so the ALIVE (and other) causes are unmasked.
constexpr uint32_t CSR_INI_SET_MASK =
    CSR_INT_BIT_FH_RX | CSR_INT_BIT_HW_ERR | CSR_INT_BIT_FH_TX |
    CSR_INT_BIT_SW_ERR | CSR_INT_BIT_RF_KILL | CSR_INT_BIT_SW_RX |
    CSR_INT_BIT_WAKEUP | CSR_INT_BIT_ALIVE | CSR_INT_BIT_RX_PERIODIC;
constexpr uint32_t CSR_MBOX_SET_REG_OS_ALIVE = 0x20; // driver tells uCode it is alive
// prepare_card_hw / set_hw_ready
constexpr uint32_t CSR_HW_IF_CONFIG_REG_BIT_NIC_READY = 0x00400000; // PCI_OWN_SEM
constexpr uint32_t CSR_HW_IF_CONFIG_REG_PREPARE       = 0x08000000; // WAKE_ME
constexpr uint32_t CSR_DBG_LINK_PWR_MGMT_REG          = 0x250;
constexpr uint32_t CSR_RESET_LINK_PWR_MGMT_DISABLED    = 0x80000000;
constexpr uint32_t CSR_GP_CNTRL_REG_FLAG_MAC_CLOCK_READY = 0x00000001;
constexpr uint32_t CSR_GP_CNTRL_REG_FLAG_INIT_DONE       = 0x00000004;
constexpr uint32_t CSR_GP_CNTRL_REG_FLAG_MAC_ACCESS_REQ  = 0x00000008;
constexpr uint32_t CSR_GP_CNTRL_REG_FLAG_GOING_TO_SLEEP  = 0x00000010;
constexpr uint32_t CSR_RESET_REG_FLAG_MASTER_DISABLED    = 0x00000004;
constexpr uint32_t CSR_RESET_REG_FLAG_STOP_MASTER        = 0x00000040;
constexpr uint32_t CSR_RESET_REG_FLAG_SW_RESET           = 0x00000080; // bit 7 (was wrongly 0x800)

// apm_init / nic_config CSR registers (if_iwmreg.h, 7000-series).
constexpr uint32_t CSR_GIO_CHICKEN_BITS = 0x100;
constexpr uint32_t CSR_GIO_CHICKEN_BITS_DIS_L0S_EXIT_TIMER = 0x20000000;
constexpr uint32_t CSR_GIO_CHICKEN_BITS_L1A_NO_L0S_RX      = 0x00800000;
constexpr uint32_t CSR_DBG_HPET_MEM_REG  = 0x240;
constexpr uint32_t CSR_DBG_HPET_MEM_VAL  = 0xFFFF0000;
constexpr uint32_t CSR_HW_IF_CONFIG_HAP_WAKE_L1A = 0x00080000;
constexpr uint32_t CSR_GIO_REG           = 0x03C;
constexpr uint32_t CSR_GIO_REG_L0S_DISABLED = 0x00000002;
constexpr uint32_t CSR_UCODE_DRV_GP1_CLR = 0x05C;
constexpr uint32_t CSR_UCODE_SW_BIT_RFKILL = 0x00000002;
constexpr uint32_t CSR_UCODE_DRV_GP1_CMD_BLOCKED = 0x00000004;
constexpr uint32_t CSR_MAC_SHADOW_REG_CTRL = 0x0A8;
constexpr uint32_t HOST_INT_TIMEOUT_DEF  = 0x40;

// Internal peripheral (PRPH) access through the HBUS target window: write the
// address (bits 0-15 = reg, bits 24-25 = byte-count-1) then read/write data.
constexpr uint32_t HBUS_BASE = 0x400;
constexpr uint32_t HBUS_TARG_PRPH_WADDR = HBUS_BASE + 0x044;
constexpr uint32_t HBUS_TARG_PRPH_RADDR = HBUS_BASE + 0x048;
constexpr uint32_t HBUS_TARG_PRPH_WDAT  = HBUS_BASE + 0x04C;
constexpr uint32_t HBUS_TARG_PRPH_RDAT  = HBUS_BASE + 0x050;
constexpr uint32_t PRPH_DWORD_CNT = 3u << 24; // (#bytes - 1) = 3 for a dword
// HBUS target-memory window: write an SRAM address to WADDR (auto-increments)
// then stream dwords into WDAT. Mirrors itlwm iwm_write_mem().
constexpr uint32_t HBUS_TARG_MEM_RADDR = HBUS_BASE + 0x00C;
constexpr uint32_t HBUS_TARG_MEM_WADDR = HBUS_BASE + 0x010;
constexpr uint32_t HBUS_TARG_MEM_WDAT  = HBUS_BASE + 0x018;
constexpr uint32_t HBUS_TARG_MEM_RDAT  = HBUS_BASE + 0x01C;
constexpr uint32_t HBUS_TARG_WRPTR     = HBUS_BASE + 0x060;
// RFH RX free-buffer write-index trigger: tells uCode how many RBs are
// available. Without this the ALIVE packet lands but command replies have
// no RX buffer (itlwm iwm_nic_rx_init writes 8 after arming the ring).
constexpr uint32_t RFH_Q0_FRBDCB_WIDX_TRG = 0x1C80;
// APMG peripheral registers (PRPH_BASE=0, APMG_BASE=0x3000).
constexpr uint32_t APMG_CLK_EN_REG        = 0x3004;
constexpr uint32_t APMG_CLK_DIS_REG       = 0x3008;
constexpr uint32_t APMG_CLK_VAL_DMA_CLK_RQT = 0x00000200;
constexpr uint32_t APMG_PCIDEV_STT_REG    = 0x3010;
constexpr uint32_t APMG_PCIDEV_STT_L1_ACT_DIS = 0x00000800;
constexpr uint32_t APMG_RTC_INT_STT_REG   = 0x301C;
constexpr uint32_t APMG_RTC_INT_STT_RFKILL = 0x10000000;
constexpr uint32_t APMG_PS_CTRL_REG       = 0x300C;
constexpr uint32_t APMG_PS_CTRL_PWR_SRC_VMAIN = 0x00000000;
constexpr uint32_t APMG_PS_CTRL_MSK_PWR_SRC  = 0x03000000;
constexpr uint32_t APMG_PS_CTRL_EARLY_PWR_OFF_RESET_DIS = 0x00400000;

// Extended SRAM window for firmware sections above 0x40000 (LMPM_CHICK prph).
constexpr uint32_t LMPM_CHICK = 0xA01FF8;
constexpr uint32_t LMPM_CHICK_EXTENDED_ADDR_SPACE = 0x01;
constexpr uint32_t FW_MEM_EXTENDED_START = 0x40000;
constexpr uint32_t FW_MEM_EXTENDED_END   = 0x57FFF;

// ---- FH (flow handler) memory -- IWM_FH_MEM_LOWER_BOUND = 0x1000 ----
constexpr uint32_t FH_MEM_LOWER_BOUND = 0x1000;
constexpr uint32_t FH_MEM_UPPER_BOUND = 0x2000;

constexpr uint32_t FH_KW_MEM_ADDR_REG            = FH_MEM_LOWER_BOUND + 0x97C; // keep-warm buffer
constexpr uint32_t FH_MEM_CBBC_0_15_LOWER_BOUND  = FH_MEM_LOWER_BOUND + 0x9D0; // TFD circular-buffer bases
constexpr uint32_t FH_MEM_RSCSR_CHNL0            = FH_MEM_LOWER_BOUND + 0xBC0; // RX SRAM control/status
constexpr uint32_t FH_RSCSR_CHNL0_STTS_WPTR_REG  = FH_MEM_RSCSR_CHNL0 + 0x000; // 8-byte RX status buffer PA
constexpr uint32_t FH_RSCSR_CHNL0_RBDCB_BASE_REG = FH_MEM_RSCSR_CHNL0 + 0x004; // RBD circular-buffer PA
constexpr uint32_t FH_RSCSR_CHNL0_RBDCB_WPTR_REG = FH_MEM_RSCSR_CHNL0 + 0x008; // driver RX write pointer
constexpr uint32_t FH_RSCSR_CHNL0_RDPTR_REG      = FH_MEM_RSCSR_CHNL0 + 0x00C; // device RX read pointer

constexpr uint32_t FH_MEM_RCSR_CHNL0_CONFIG_REG  = FH_MEM_LOWER_BOUND + 0xC00; // RX DMA config
constexpr uint32_t FH_RCSR_CHNL0_RBDCB_WPTR_REG  = FH_MEM_RCSR_CHNL0_CONFIG_REG + 0x008;
constexpr uint32_t FH_RCSR_CHNL0_FLUSH_RB_REQ    = FH_MEM_RCSR_CHNL0_CONFIG_REG + 0x010;

constexpr uint32_t FH_MEM_RSSR_SHARED_CTRL_REG   = FH_MEM_LOWER_BOUND + 0xC40;
constexpr uint32_t FH_MEM_RSSR_RX_STATUS_REG     = FH_MEM_LOWER_BOUND + 0xC44;
constexpr uint32_t FH_RSSR_CHNL0_RX_STATUS_CHNL_IDLE = 0x01000000; // bit 24

constexpr uint32_t FH_MEM_TCSR_LOWER_BOUND       = FH_MEM_LOWER_BOUND + 0xD00; // TX DMA channels
constexpr uint32_t FH_TCSR_CHNL_NUM              = 8;
constexpr uint32_t FH_MEM_TSSR_LOWER_BOUND       = FH_MEM_LOWER_BOUND + 0xEA0;
constexpr uint32_t FH_MEM_TSSR_TX_STATUS_REG     = FH_MEM_TSSR_LOWER_BOUND + 0x010;
constexpr uint32_t FH_MEM_TSSR_TX_ERROR_REG      = FH_MEM_TSSR_LOWER_BOUND + 0x018;

inline uint32_t FH_MEM_CBBC_QUEUE(unsigned q) {
  // IWM_FH_MEM_CBBC_QUEUE: queues 0-15 at 0x19D0, 16-19 at 0x1BF0,
  // 20-31 at 0x1B20 (4 bytes apart). The old 0x19D0+4q for every q hit
  // unrelated FH registers for q >= 16.
  if (q < 16) return FH_MEM_CBBC_0_15_LOWER_BOUND + 4 * q;
  if (q < 20) return FH_MEM_LOWER_BOUND + 0xBF0 + 4 * (q - 16);
  return FH_MEM_LOWER_BOUND + 0xB20 + 4 * (q - 20);
}
inline uint32_t FH_TCSR_CHNL_TX_CONFIG_REG(unsigned ch) {
  return FH_MEM_TCSR_LOWER_BOUND + 0x20 * ch;
}
inline uint32_t FH_TCSR_CHNL_TX_CREDIT_REG(unsigned ch) {
  return FH_MEM_TCSR_LOWER_BOUND + 0x20 * ch + 0x4;
}
inline uint32_t FH_TCSR_CHNL_TX_BUF_STS_REG(unsigned ch) {
  return FH_MEM_TCSR_LOWER_BOUND + 0x20 * ch + 0x8;
}

// RX config register (RCSR_CHNL0_CONFIG_REG) bit fields / values.
constexpr uint32_t FH_RCSR_CHNL0_RX_CONFIG_RB_TIMEOUT_MSK = 0x00000FF0;
constexpr uint32_t FH_RCSR_CHNL0_RX_CONFIG_IRQ_DEST_MSK   = 0x00001000;
constexpr uint32_t FH_RCSR_CHNL0_RX_CONFIG_RB_SIZE_MSK    = 0x00030000;
constexpr uint32_t FH_RCSR_CHNL0_RX_CONFIG_RBDBC_SIZE_MSK = 0x00F00000;
constexpr uint32_t FH_RCSR_CHNL0_RX_CONFIG_DMA_CHNL_EN_MSK = 0xC0000000;
constexpr uint32_t FH_RCSR_RX_CONFIG_RBDCB_SIZE_POS       = 20;
constexpr uint32_t FH_RCSR_RX_CONFIG_REG_VAL_RB_SIZE_4K   = 0x00000000;
constexpr uint32_t FH_RCSR_CHNL0_RX_CONFIG_IRQ_DEST_INT_HOST_VAL = 0x00001000;
constexpr uint32_t FH_RCSR_RX_CONFIG_CHNL_EN_ENABLE_VAL   = 0x80000000;
constexpr unsigned RX_RB_TIMEOUT = 0x11;

// TX config register (TCSR) bit fields / values.
constexpr uint32_t FH_TCSR_TX_CONFIG_REG_VAL_DMA_CREDIT_ENABLE  = 0x00000008;
constexpr uint32_t FH_TCSR_TX_CONFIG_REG_VAL_DMA_CREDIT_DISABLE = 0x00000000;
constexpr uint32_t FH_TCSR_TX_CONFIG_REG_VAL_DMA_CHNL_ENABLE    = 0x80000000;
constexpr uint32_t FH_TCSR_TX_CONFIG_REG_VAL_DMA_CHNL_PAUSE     = 0x00000000;
constexpr uint32_t FH_TCSR_TX_CONFIG_REG_VAL_CIRQ_HOST_ENDTFD   = 0x00100000;
constexpr uint32_t FH_TCSR_CHNL_TX_BUF_STS_REG_VAL_TFDB_VALID   = 0x00000003;
constexpr unsigned  FH_TCSR_CHNL_TX_BUF_STS_REG_POS_TB_NUM = 20;
constexpr unsigned  FH_TCSR_CHNL_TX_BUF_STS_REG_POS_TB_IDX = 12;

// Firmware upload through the FH service channel (iwm_firmware_load_chunk).
// The driver writes the firmware bytes into an AWE/DMA buffer, points the TFDIB
// at it, sets the destination SRAM address, then kicks the channel; completion
// is signalled by TFDB_VALID clearing, which user mode can POLL via regproxy.
constexpr uint32_t FH_TFDIB_LOWER_BOUND  = FH_MEM_LOWER_BOUND + 0x900; // 0x1900
constexpr uint32_t FH_SRVC_LOWER_BOUND   = FH_MEM_LOWER_BOUND + 0x9C8; // 0x19C8
constexpr uint32_t FH_MEM_TFDIB_DRAM_ADDR_LSB_MSK = 0xFFFFFFFF;
constexpr unsigned  FH_MEM_TFDIB_REG1_ADDR_BITSHIFT = 28;
constexpr uint32_t FH_MEM_TB_MAX_LENGTH = 0x20000; // 128 KiB max descriptor
constexpr unsigned  FH_SRVC_CHNL = 9; // firmware upload service channel
inline uint32_t FH_SRVC_CHNL_SRAM_ADDR_REG(unsigned ch) {
  return FH_SRVC_LOWER_BOUND + (ch - FH_SRVC_CHNL) * 4;
}
inline uint32_t FH_TFDIB_CTRL0_REG(unsigned ch) { return FH_TFDIB_LOWER_BOUND + 8 * ch; }
inline uint32_t FH_TFDIB_CTRL1_REG(unsigned ch) { return FH_TFDIB_LOWER_BOUND + 8 * ch + 4; }

// RX/TX service channels and queue numbering (legacy, non-DQA).
constexpr unsigned CMD_QUEUE        = 9;
constexpr unsigned AUX_QUEUE        = 15;
constexpr unsigned OFFCHANNEL_QUEUE = 8;
constexpr unsigned MAX_QUEUES       = 31;
// The 3165 has very little sub-4 GiB lockable physical memory (~170-220 pages
// on the target machine after grow). 256 receive buffers would need 256 pages
// alone, which exceeds the whole pool. 64 RBDs (256 KiB of 4 KiB buffers) is a
// legal RBDCB size (log2 = 6) and ample for a monitor/injection client.
constexpr unsigned RX_QUEUE_SIZE    = 64;
constexpr unsigned RX_QUEUE_MASK    = 63;
constexpr unsigned RX_QUEUE_SIZE_LOG = 6;

// TFD (transmit frame descriptor) geometry.
constexpr unsigned NUM_OF_TBS           = 20;
constexpr unsigned TFD_QUEUE_SIZE_MAX   = 256;
constexpr unsigned TFD_QUEUE_SIZE_BC_DUP = 64;
constexpr unsigned TFD_QUEUE_BC_SIZE    = TFD_QUEUE_SIZE_MAX + TFD_QUEUE_SIZE_BC_DUP; // 320
constexpr unsigned TFD_SIZE             = 128; // bytes per TFD

// ---- Firmware alive/ready (shared memory, not a single CSR) ----
// Alive response is written by uCode into shared memory; its SRAM address is
// reported through the DRAM interrupt table. The 7000-series uses v1/v2 of
// iwm_alive_resp (see iwm_hw.h). Magic/status values from if_iwmreg.h:
constexpr uint16_t ALIVE_STATUS_ERR = 0xDEAD;
constexpr uint16_t ALIVE_STATUS_OK  = 0xCAFE;
constexpr uint32_t ALIVE_RESP_UCODE_OK = 1u << 0;
constexpr uint32_t ALIVE_RESP_RFKILL   = 1u << 1;
constexpr uint8_t  FW_TYPE_HW      = 0;
constexpr uint8_t  FW_TYPE_PROT    = 1;
constexpr uint8_t  FW_TYPE_AP      = 2;
constexpr uint32_t FW_SUBTYPE_FULL_FEATURE = 0;
// Notification IDs used on the ready path.
constexpr uint8_t  NOTIF_ALIVE        = 0x1;  // IWM_ALIVE: uCode posts alive_resp_v1 as an RX packet
constexpr uint32_t INIT_COMPLETE_NOTIF = 0x4;
// ---- TX scheduler (SCD) -- post_alive, 7000-series -------------------------
// IWM_SCD_BASE = IWM_PRPH_BASE(0) + 0xa02c00. These are PRPH addresses.
constexpr uint32_t SCD_BASE = 0xA02C00;
constexpr uint32_t SCD_SRAM_BASE_ADDR = SCD_BASE + 0x000;
constexpr uint32_t SCD_DRAM_BASE_ADDR = SCD_BASE + 0x008;
constexpr uint32_t SCD_TXFACT         = SCD_BASE + 0x010;
// SCD_GP_CTRL (Linux iwl-prph.h): iwl_pcie_tx_init sets AUTO_ACTIVE_MODE, and
// ENABLE_31_QUEUES on families with more than 20 queues (7000 has 31).
constexpr uint32_t SCD_GP_CTRL                   = SCD_BASE + 0x1A8;
constexpr uint32_t SCD_GP_CTRL_ENABLE_31_QUEUES  = 1u << 0;
constexpr uint32_t SCD_GP_CTRL_AUTO_ACTIVE_MODE  = 1u << 18;
constexpr uint32_t SCD_EN_CTRL        = SCD_BASE + 0x254;
constexpr uint32_t SCD_CHAINEXT_EN    = SCD_BASE + 0x244;
constexpr uint32_t SCD_AGGR_SEL       = SCD_BASE + 0x248;
inline uint32_t SCD_QUEUE_RDPTR(unsigned q) {
  return q < 20 ? SCD_BASE + 0x068 + q * 4 : SCD_BASE + 0x2B4 + q * 4;
}
inline uint32_t SCD_QUEUE_STATUS_BITS(unsigned q) {
  return q < 20 ? SCD_BASE + 0x10C + q * 4 : SCD_BASE + 0x334 + q * 4;
}
// SCD context SRAM offsets, relative to sched_base (alive_resp.scd_base_ptr).
constexpr uint32_t SCD_CONTEXT_MEM_LOWER_BOUND = 0x600;
constexpr uint32_t SCD_TRANS_TBL_MEM_UPPER_BOUND = 0x808;
constexpr uint32_t SCD_CONTEXT_WORDS =
    (SCD_TRANS_TBL_MEM_UPPER_BOUND - SCD_CONTEXT_MEM_LOWER_BOUND) / 4; // 130
inline uint32_t SCD_CONTEXT_QUEUE_OFFSET(unsigned q) {
  return SCD_CONTEXT_MEM_LOWER_BOUND + q * 8;
}
// Queue status-bit fields (IWM_SCD_QUEUE_STTS_REG_*).
constexpr uint32_t SCD_QUEUE_STTS_POS_TXF      = 0;
constexpr uint32_t SCD_QUEUE_STTS_POS_ACTIVE   = 3;
constexpr uint32_t SCD_QUEUE_STTS_POS_WSL      = 4;
constexpr uint32_t SCD_QUEUE_STTS_POS_SCD_ACT_EN = 19;
constexpr uint32_t SCD_QUEUE_STTS_MSK          = 0x017F0000;
constexpr uint32_t SCD_QUEUE_CTX_REG2_WIN_SIZE_POS = 0;
constexpr uint32_t SCD_QUEUE_CTX_REG2_WIN_SIZE_MSK = 0x0000007F;
constexpr uint32_t SCD_QUEUE_CTX_REG2_FRAME_LIMIT_POS = 16;
constexpr uint32_t SCD_QUEUE_CTX_REG2_FRAME_LIMIT_MSK = 0x007F0000;
constexpr uint32_t SCD_FRAME_LIMIT = 64;
// Command queue and FIFO (non-DQA 7000 path): IWM_CMD_QUEUE=9, TX_FIFO_CMD=7.
constexpr uint32_t CMD_QUEUE_ID = 9;
// Queue numbers in use for this session. Legacy (non-DQA) ucode: command
// queue 9, AUX/monitor-inject queue 15. DQA ucode (the AC 3168, as Linux and
// OpenBSD always run it): command 0, AUX 1, monitor inject 2. Chosen once per
// session, before the first start_hw, by iwm::session.
inline unsigned g_cmd_queue = CMD_QUEUE_ID;
inline unsigned g_aux_queue = 15;
inline unsigned g_tx_queue = 15;
constexpr uint32_t TX_FIFO_CMD  = 7;
// SCD auto-retry chicken bit (FH_TX_CHICKEN_BITS_REG).
constexpr uint32_t FH_TX_CHICKEN_BITS_REG = FH_MEM_LOWER_BOUND + 0xE98;
constexpr uint32_t FH_TX_CHICKEN_BITS_SCD_AUTO_RETRY_EN = 0x00000002;

// Shared-memory offsets are reported by the firmware, not fixed here.
// These anchors are kept for the offline memory mirror in iwm_hw.h.
constexpr uint32_t ALIVE_OFF           = 0x0000;
constexpr uint32_t ERROR_EVENT_TABLE_OFF = 0x0900;

// Kept as an alias for code that referenced the Stage 3 name.
constexpr uint32_t IWM_ALIVE_TIMESTAMP = 0x0000;

// ---- Device identity helpers ----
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
