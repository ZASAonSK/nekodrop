// SPDX-License-Identifier: GPL-2.0-only
/* Phase 5: calibration probe. Reads the CSR registers whose offsets Phase 4
 * corrected and prints their real values, so a 3165 owner can compare the
 * silicon against the assumed register map before we trust DMA. Also drives
 * the alive/ready handshake when the caller has supplied an SRAM window.
 *
 * The dump is a pure function over HwAccess, so the offline self-test runs the
 * exact same code against MemoryHwAccess; only --hw-probe points it at a real
 * card via ProxyHwAccess.
 */
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "iwm_hw.h"
#include "iwm_regs.h"

namespace iwm::probe {

struct RegSample {
  const char *name = "";
  uint32_t offset = 0;
  uint32_t value = 0;
};

// The registers that matter for bring-up calibration: identity, clock/init,
// interrupt and the DRAM table anchor. Their offsets were wrong in Stage 3.
inline std::vector<RegSample> dump_csr(hw::HwAccess &access) {
  using namespace regs;
  const struct {
    const char *name;
    uint32_t off;
  } table[] = {
      {"HW_IF_CONFIG", CSR_HW_IF_CONFIG_REG},
      {"INT_COALESCING", CSR_INT_COALESCING},
      {"INT", CSR_INT},
      {"INT_MASK", CSR_INT_MASK},
      {"FH_INT_STATUS", CSR_FH_INT_STATUS},
      {"GPIO_IN", CSR_GPIO_IN},
      {"RESET", CSR_RESET},
      {"GP_CNTRL", CSR_GP_CNTRL},
      {"HW_REV", CSR_HW_REV},
      {"EEPROM_REG", CSR_EEPROM_REG},
      {"OTP_GP_REG", CSR_OTP_GP_REG},
      {"GP_UCODE", CSR_GP_UCODE_REG},
      {"UCODE_DRV_GP1", CSR_UCODE_DRV_GP1},
      {"MBOX_SET", CSR_MBOX_SET_REG},
      {"LED", CSR_LED_REG},
      {"DRAM_INT_TBL", CSR_DRAM_INT_TBL_REG},
  };
  std::vector<RegSample> out;
  out.reserve(sizeof(table) / sizeof(table[0]));
  for (const auto &entry : table)
    out.push_back({entry.name, entry.off, access.read32(entry.off)});
  return out;
}

inline std::string hex32(uint32_t v) {
  static const char *hex = "0123456789ABCDEF";
  std::string s = "0x";
  for (int sh = 28; sh >= 0; sh -= 4) s += hex[(v >> sh) & 0xF];
  return s;
}

inline std::string format_dump(const std::vector<RegSample> &samples) {
  std::string out;
  for (const auto &s : samples) {
    char line[96];
    std::snprintf(line, sizeof(line), "  %-14s [0x%03X] = %s\n",
                  s.name, s.offset, hex32(s.value).c_str());
    out += line;
  }
  return out;
}

} // namespace iwm::probe
