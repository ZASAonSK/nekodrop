// SPDX-License-Identifier: GPL-2.0-only
/* Phase 5: a real HwAccess implementation over iwxradio's RegProxy client.
 *
 * RegProxy is the UMDF register-proxy driver binding to the card: it maps
 * BAR0 and performs MMIO reads/writes for a user-mode process (one round trip
 * per batch). ProxyHwAccess forwards the Phase 4 HwAccess contract to it, so
 * the same wait_alive_ready() state machine runs against a real 3165.
 *
 * The one thing RegProxy cannot do is read host DRAM, where uCode writes the
 * alive response. That needs a locked/mapped page window (AweDmaPool). So
 * read_sram() only works after set_sram_window() supplies such a view; otherwise
 * it fails with an explicit error. --hw-probe therefore still produces useful
 * calibration data (CSR registers) even without the Lock Pages privilege.
 *
 * Nothing here binds a driver or opens a device by itself: the caller opens a
 * RegProxy and hands it in. The 3165 profile stays inactive in the catalogue.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "iwm_hw.h"
#include "proxy.h"

namespace iwm::hw {

class ProxyHwAccess final : public HwAccess {
public:
  explicit ProxyHwAccess(RegProxy &proxy) : _proxy(proxy) {}

  bool open(std::string &error) override {
    if (!_proxy.is_open() && !_proxy.open(error)) return false;
    return true;
  }
  bool is_open() const override { return _proxy.is_open(); }
  uint16_t device_id() const override { return _proxy.device(); }

  uint32_t read32(uint32_t offset) override { return _proxy.read32(offset); }
  void write32(uint32_t offset, uint32_t value) override { _proxy.write32(offset, value); }
  void write8(uint32_t offset, uint8_t value) override { _proxy.write8(offset, value); }
  void set_bits(uint32_t offset, uint32_t bits) override { _proxy.set_bits(offset, bits); }
  void clear_bits(uint32_t offset, uint32_t bits) override { _proxy.clear_bits(offset, bits); }

  // uCode writes the alive response into host DRAM, not BAR0. Supply the
  // mapped window (from AweDmaPool) before calling wait_alive_ready(); without
  // it we fail loudly instead of reading bogus MMIO as SRAM.
  void set_sram_window(uint8_t *base, size_t size) {
    _sram = base;
    _sram_size = size;
  }
  bool read_sram(uint32_t offset, uint8_t *dst, size_t len) override {
    if (!_sram || offset + len > _sram_size) return false;
    for (size_t i = 0; i < len; ++i) dst[i] = _sram[offset + i];
    return true;
  }

  // Give the driver writes to replay if our process dies mid-calibration, so
  // it disables DMA before Windows reuses the locked pages.
  bool arm_close_ops(std::string &error) {
    std::vector<RegOp> ops;
    ops.push_back({regs::FH_TCSR_CHNL_TX_CONFIG_REG(0), 0u, 1});
    ops.push_back({regs::FH_MEM_RCSR_CHNL0_CONFIG_REG, 0u, 1});
    if (!_proxy.set_close_ops(ops)) {
      error = "regproxy set_close_ops failed";
      return false;
    }
    return true;
  }

  const RegProxy &proxy() const { return _proxy; }

private:
  RegProxy &_proxy;
  uint8_t *_sram = nullptr;
  size_t _sram_size = 0;
};

} // namespace iwm::hw
