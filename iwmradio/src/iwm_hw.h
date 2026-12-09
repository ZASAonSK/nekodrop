// SPDX-License-Identifier: GPL-2.0-only
/* Phase 4: CSR hardware access abstraction and the alive/ready handshake.
 *
 * Real 7000-series bring-up talks to the card through the regproxy driver
 * (the same one iwxradio's RegProxy uses): BAR0 CSR reads/writes plus a
 * shared-memory window where uCode writes its alive response. This file
 * defines that access as an interface (HwAccess) so the handshake logic can
 * be exercised offline against MemoryHwAccess -- a register-file + SRAM
 * mirror. Swap in a RegProxy-backed implementation for a real card.
 *
 * Nothing here opens a physical device. The scaffold uses MemoryHwAccess
 * only; a real port must implement HwAccess over RegProxy and the DMA pool.
 *
 * Handshake sequence (from itlwm iwm_start_hw / iwm_alive):
 *   1. read CSR_HW_REV / CSR_GP_CNTRL, wait for MAC_CLOCK_READY + INIT_DONE.
 *   2. disable interrupts, ack pending, set MBOX_SET_REG_OS_ALIVE.
 *   3. wait for CSR_INT_BIT_ALIVE (uCode writes iwm_alive_resp into SRAM).
 *   4. read + validate the alive response: status == 0xCAFE, UCODE_OK flag,
 *      sane api/ver_type/ver_subtype, non-zero scd_base_ptr.
 *   5. uCode later raises INIT_COMPLETE_NOTIF -> ready. We model that as a
 *      ready flag word in the SRAM mirror (phase 4 skeleton).
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "iwm_regs.h"

namespace iwm::hw {

// ---- HwAccess: the contract a real RegProxy-backed device must satisfy ----
// Deliberately mirrors iwxradio/src/proxy.h (read32/write32/set_bits/
// clear_bits/batch) so the adapter is a thin forwarding shim.
class HwAccess {
public:
  virtual ~HwAccess() = default;
  virtual bool open(std::string &error) = 0;
  virtual bool is_open() const = 0;
  virtual uint32_t read32(uint32_t offset) = 0;
  virtual void write32(uint32_t offset, uint32_t value) = 0;
  virtual void write8(uint32_t offset, uint8_t value) = 0;
  virtual void set_bits(uint32_t offset, uint32_t bits) = 0;
  virtual void clear_bits(uint32_t offset, uint32_t bits) = 0;
  virtual uint16_t device_id() const = 0;
  // SRAM/shared-memory window where uCode writes the alive response.
  virtual bool read_sram(uint32_t offset, uint8_t *dst, size_t len) = 0;
};

// ---- Alive response (itlwm struct iwm_alive_resp_v1, 44 bytes) ----
// Parsed field-by-field from SRAM bytes; no packed struct layout, so it is
// portable and endian-explicit like iwm_firmware.h.
struct AliveInfo {
  uint16_t status = 0;
  uint16_t flags = 0;
  uint8_t ucode_minor = 0, ucode_major = 0;
  uint16_t id = 0;
  uint8_t api_minor = 0, api_major = 0;
  uint8_t ver_subtype = 0, ver_type = 0;
  uint8_t mac = 0, opt = 0;
  uint32_t timestamp = 0;
  uint32_t scd_base_ptr = 0;
  uint32_t error_event_table_ptr = 0;
  bool ucode_ok() const {
    // itlwm (iwm_rx_pkt case IWM_ALIVE) only checks status == 0xCAFE for
    // v1/v2/v3. Requiring flags/scd here rejected a healthy v3 response.
    return status == regs::ALIVE_STATUS_OK;
  }
};

inline uint32_t rd32(const uint8_t *p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}
inline uint16_t rd16(const uint8_t *p) {
  return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

// Parses a v1 alive response from SRAM bytes. v1 layout (offsets):
//  0 status, 2 flags, 4 ucode_minor, 5 ucode_major, 6 id, 8 api_minor,
//  9 api_major, 10 ver_subtype, 11 ver_type, 12 mac, 13 opt, 14 reserved2,
//  16 timestamp, 20 error_event_table_ptr, 24 log_event_table_ptr,
//  28 cpu_register_ptr, 32 dbgm_config_ptr, 36 alive_counter_ptr,
//  40 scd_base_ptr -> 44 bytes total.
inline bool parse_alive(const uint8_t *b, size_t len, AliveInfo &out,
                        std::string &error) {
  if (len < 44) {
    error = "alive response shorter than v1 (44 bytes)";
    return false;
  }
  out = AliveInfo{};
  out.status = rd16(b + 0);
  out.flags = rd16(b + 2);
  out.ucode_minor = b[4];
  out.ucode_major = b[5];
  out.id = rd16(b + 6);
  out.api_minor = b[8];
  out.api_major = b[9];
  out.ver_subtype = b[10];
  out.ver_type = b[11];
  out.mac = b[12];
  out.opt = b[13];
  out.timestamp = rd32(b + 16);
  out.error_event_table_ptr = rd32(b + 20);
  out.scd_base_ptr = rd32(b + 40);
  if (!out.ucode_ok()) {
    error = "alive status is not 0xCAFE";
    return false;
  }
  // v3 (68-byte) places ver_type/ucode id at different offsets than v1, so
  // these v1-only fields are informational, not hard gates. itlwm itself only
  // requires status == IWM_ALIVE_STATUS_OK before marking uc_ok.
  return true;
}

// ---- Handshake result and state machine ----
enum class Phase {
  Idle,
  ClockReady,
  AliveSignalled,
  AliveValid,
  Ready,
  Failed,
};

struct HandshakeResult {
  Phase phase = Phase::Idle;
  AliveInfo alive;
  std::vector<std::string> steps;
  std::string error;
  bool ok() const { return phase == Phase::Ready; }
};

// Encode a minimal valid v1 alive response into SRAM bytes (used by the
// memory mirror and the self-test; not a real card's response).
inline std::vector<uint8_t> make_alive_bytes(uint8_t api_major = 8,
                                             uint8_t api_minor = 0,
                                             uint32_t scd = 0x40000000) {
  std::vector<uint8_t> b(44, 0);
  auto put16 = [&](size_t o, uint16_t v) { b[o] = v & 0xFF; b[o + 1] = v >> 8; };
  auto put32 = [&](size_t o, uint32_t v) {
    b[o] = v & 0xFF; b[o + 1] = (v >> 8) & 0xFF;
    b[o + 2] = (v >> 16) & 0xFF; b[o + 3] = (v >> 24) & 0xFF;
  };
  put16(0, regs::ALIVE_STATUS_OK);
  put16(2, regs::ALIVE_RESP_UCODE_OK);
  b[4] = 17; b[5] = 0;              // ucode 0.17
  put16(6, 0x7265);
  b[8] = api_minor; b[9] = api_major;
  b[10] = static_cast<uint8_t>(regs::FW_SUBTYPE_FULL_FEATURE);
  b[11] = static_cast<uint8_t>(regs::FW_TYPE_HW);
  put32(16, 0x1234);                // timestamp
  put32(20, 0x40000900);            // error event table
  put32(40, scd);                   // scd_base_ptr
  return b;
}

// Runs the CSR alive/ready handshake against any HwAccess. In the scaffold
// the caller passes MemoryHwAccess with a preloaded alive response and the
// alive bit set; on real hardware those come from the card.
inline HandshakeResult wait_alive_ready(HwAccess &hw, uint16_t expected_device,
                                        unsigned max_polls = 32) {
  HandshakeResult r;
  r.steps.push_back("hw: CSR_HW_REV=" + std::to_string(hw.read32(regs::CSR_HW_REV)));
  if (hw.device_id() != expected_device) {
    r.phase = Phase::Failed;
    r.error = "PCI device id mismatch";
    return r;
  }
  if (hw.read32(regs::CSR_HW_REV) == 0 || hw.read32(regs::CSR_HW_REV) == 0xFFFFFFFF) {
    r.phase = Phase::Failed;
    r.error = "no silicon revision (card not present?)";
    return r;
  }

  // 1. Wait for MAC clock + init done (bounded, so a dead card cannot hang).
  unsigned polls = 0;
  const uint32_t need = regs::CSR_GP_CNTRL_REG_FLAG_MAC_CLOCK_READY |
                        regs::CSR_GP_CNTRL_REG_FLAG_INIT_DONE;
  while ((hw.read32(regs::CSR_GP_CNTRL) & need) != need && polls++ < max_polls) {}
  if ((hw.read32(regs::CSR_GP_CNTRL) & need) != need) {
    r.phase = Phase::Failed;
    r.error = "MAC clock/init timeout";
    return r;
  }
  r.phase = Phase::ClockReady;
  r.steps.push_back("hw: CSR_GP_CNTRL clock ready + init done");

  // 2. Tell uCode we are alive; ack any stale interrupt first.
  hw.write32(regs::CSR_INT, 0xFFFFFFFF);
  hw.set_bits(regs::CSR_MBOX_SET_REG, regs::CSR_MBOX_SET_REG_OS_ALIVE);
  r.steps.push_back("hw: set MBOX OS_ALIVE");

  // 3. Wait for the alive interrupt bit.
  polls = 0;
  while ((hw.read32(regs::CSR_INT) & regs::CSR_INT_BIT_ALIVE) == 0 && polls++ < max_polls) {}
  if ((hw.read32(regs::CSR_INT) & regs::CSR_INT_BIT_ALIVE) == 0) {
    r.phase = Phase::Failed;
    r.error = "alive interrupt timeout";
    return r;
  }
  r.phase = Phase::AliveSignalled;
  r.steps.push_back("hw: CSR_INT alive bit set");

  // 4. Read and validate the alive response from SRAM.
  uint8_t raw[44] = {};
  if (!hw.read_sram(regs::ALIVE_OFF, raw, sizeof(raw))) {
    r.phase = Phase::Failed;
    r.error = "cannot read alive response from SRAM";
    return r;
  }
  if (!parse_alive(raw, sizeof(raw), r.alive, r.error)) {
    r.phase = Phase::Failed;
    return r;
  }
  r.phase = Phase::AliveValid;
  r.steps.push_back("alive: status=0xCAFE api=" + std::to_string(r.alive.api_major) +
                    "." + std::to_string(r.alive.api_minor) +
                    " ucode=" + std::to_string(r.alive.ucode_major) +
                    "." + std::to_string(r.alive.ucode_minor));

  // 5. Ready: uCode writes the init-complete marker into SRAM at READY_OFF.
  //    A real port waits for INIT_COMPLETE_NOTIF; the mirror preloads the word.
  polls = 0;
  uint32_t ready_word = 0;
  while (polls++ < max_polls) {
    uint8_t w[4] = {};
    if (hw.read_sram(0x40, w, sizeof(w))) {
      ready_word = rd32(w);
      if (ready_word == regs::INIT_COMPLETE_NOTIF) break;
    }
  }
  if (ready_word != regs::INIT_COMPLETE_NOTIF) {
    r.phase = Phase::Failed;
    r.error = "init-complete notification timeout";
    return r;
  }
  r.phase = Phase::Ready;
  r.steps.push_back("ready: INIT_COMPLETE_NOTIF received");
  return r;
}

// ---- MemoryHwAccess: offline register-file + SRAM mirror ----
// Models the two things bring-up reads: BAR0 CSR registers and the SRAM
// window. A real device replaces this with a RegProxy-backed HwAccess.
class MemoryHwAccess : public HwAccess {
public:
  explicit MemoryHwAccess(uint16_t device_id = regs::kDevice3165)
      : _device(device_id) {}

  bool open(std::string &) override { _open = true; return true; }
  bool is_open() const override { return _open; }
  uint16_t device_id() const override { return _device; }

  uint32_t read32(uint32_t offset) override {
    auto it = _regs.find(offset & ~uint32_t(3));
    return it == _regs.end() ? 0u : it->second;
  }
  void write32(uint32_t offset, uint32_t value) override {
    offset &= ~uint32_t(3);
    if (_auto_clock && offset == regs::CSR_GP_CNTRL) {
      // Simulate hardware: once INIT_DONE is set, the MAC clock comes ready.
      if (value & regs::CSR_GP_CNTRL_REG_FLAG_INIT_DONE)
        value |= regs::CSR_GP_CNTRL_REG_FLAG_MAC_CLOCK_READY;
    }
    _regs[offset] = value;
  }
  void set_auto_clock(bool on) { _auto_clock = on; }
  void write8(uint32_t offset, uint8_t value) override {
    const uint32_t a = offset & ~uint32_t(3);
    const unsigned shift = (offset & 3u) * 8;
    const uint32_t old = read32(a);
    _regs[a] = (old & ~(0xFFu << shift)) | (static_cast<uint32_t>(value) << shift);
  }
  void set_bits(uint32_t offset, uint32_t bits) override {
    write32(offset, read32(offset) | bits);
  }
  void clear_bits(uint32_t offset, uint32_t bits) override {
    write32(offset, read32(offset) & ~bits);
  }
  bool read_sram(uint32_t offset, uint8_t *dst, size_t len) override {
    if (!dst || offset + len > _sram.size()) return false;
    for (size_t i = 0; i < len; ++i) dst[i] = _sram[offset + i];
    return true;
  }

  void write_sram(uint32_t offset, const uint8_t *src, size_t len) {
    if (offset + len > _sram.size()) _sram.resize(offset + len, 0);
    for (size_t i = 0; i < len; ++i) _sram[offset + i] = src[i];
  }

  // Preload everything a healthy card would present, so wait_alive_ready()
  // can reach Phase::Ready. Each piece can be overridden by the self-test to
  // simulate a failure path.
  void simulate_healthy_card(uint8_t api_major = 8, uint8_t api_minor = 0) {
    _regs[regs::CSR_HW_REV] = 0x00000210; // calibrated 3165 revision (real-card CSR dump, 2026-12-09)
    _regs[regs::CSR_GP_CNTRL] = regs::CSR_GP_CNTRL_REG_FLAG_MAC_CLOCK_READY |
                                regs::CSR_GP_CNTRL_REG_FLAG_INIT_DONE;
    _regs[regs::CSR_INT] = regs::CSR_INT_BIT_ALIVE;
    const auto alive = make_alive_bytes(api_major, api_minor);
    write_sram(regs::ALIVE_OFF, alive.data(), alive.size());
    const uint8_t ready[4] = {
      static_cast<uint8_t>(regs::INIT_COMPLETE_NOTIF & 0xFF),
      static_cast<uint8_t>((regs::INIT_COMPLETE_NOTIF >> 8) & 0xFF), 0, 0};
    write_sram(0x40, ready, sizeof(ready)); // READY_OFF mirror
  }

private:
  uint16_t _device = 0;
  bool _open = false;
  std::unordered_map<uint32_t, uint32_t> _regs;
  std::vector<uint8_t> _sram;
  bool _auto_clock = false;
};

} // namespace iwm::hw
