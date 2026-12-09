// SPDX-License-Identifier: GPL-2.0-only
/* Minimal scaffold for Intel 7000-series (iwm) cards, starting with 3165.
 *
 * Only the core listener/injector calls of radio_backend.h are implemented.
 * Every optional capability is off: no firmware load, no station, no scan,
 * no Block Ack, no aggregation. The real bring-up (iwlwifi-7265D-29.ucode,
 * FH DMA queues, channel flags) is Stage 3 and replaces the bodies below.
 *
 * `scaffold` mode exists so the launch grammar and the radio pipe can be
 * tested without the card. Without it open() refuses to start, so an
 * experimental build cannot silently pretend to drive hardware.
 */
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>

#include "iwm_firmware.h"
#include "iwm_regs.h"
#include "radio_backend.h"

namespace iwm {

constexpr RadioCapabilities capabilities() {
  RadioCapabilities c{};
  c.backend = "iwm";
  c.max_tx_window = radio::kDefaultTxWindow;
  return c;
}

// Stage 3 bring-up state machine. Deliberately file-only: it validates the
// firmware container and steps through the logical alive/ready phases, but
// never maps a PCI BAR or touches a queue. A real device port replaces the
// stubs; the state names and order stay the same so callers/tests are stable.
enum class BringUp {
  Idle,
  FirmwareLoaded,
  Alive,
  Ready,
  Failed,
};

struct BringUpResult {
  BringUp state = BringUp::Idle;
  FwImage firmware;
  uint16_t device_id = 0;
  std::string error;
  std::vector<std::string> steps;

  bool ok() const { return state == BringUp::Ready; }
};

// Runs the file-side part of bring-up. `firmware_dir` is the directory that
// build-installer.ps1 stages the ucode files into. With a valid image we
// reach BringUp::Ready; a missing/invalid file stops at Failed with `error`.
// No hardware access happens here regardless of the arguments.
inline BringUpResult bring_up_from_file(uint16_t device_id,
                                        const std::string &firmware_dir) {
  BringUpResult r;
  r.device_id = device_id;
  if (!regs::supported_device(device_id)) {
    r.state = BringUp::Failed;
    r.error = "unsupported device id";
    return r;
  }
  const char *name = firmware_name_for_device(device_id);
  if (!name) {
    r.state = BringUp::Failed;
    r.error = "no firmware name for device";
    return r;
  }
  r.steps.push_back(std::string("device: ") + regs::device_name(device_id));

  const std::string path = firmware_dir.empty()
      ? std::string(name)
      : firmware_dir + "/" + name;
  if (!load_firmware_file(path, r.firmware, r.error)) {
    r.state = BringUp::Failed;
    return r;
  }
  r.steps.push_back("firmware: " + r.firmware.human + " (api " +
                    std::to_string(r.firmware.version.api) + ", " +
                    std::to_string(r.firmware.tlv_count()) + " TLVs)");
  r.state = BringUp::FirmwareLoaded;

  // Logical handshake phases. On real hardware these read the alive/ready
  // magic from shared memory; here they follow from a parsed image.
  r.steps.push_back("alive: firmware parsed, awaiting real CSR handshake");
  r.state = BringUp::Alive;
  if (!r.firmware.find(UcodeTlv::SecRt)) {
    r.state = BringUp::Failed;
    r.error = "firmware has no SEC_RT section";
    return r;
  }
  r.steps.push_back("ready: SEC_RT present (queues still unimplemented)");
  r.state = BringUp::Ready;
  return r;
}

} // namespace iwm

class IwmDevice {
public:
  using Options = RadioOpenOptions;
  using Logger = RadioLogger;
  using RxHandler = RadioRxHandler;
  using TxStatusHandler = RadioTxStatusHandler;

  static constexpr RadioCapabilities kCapabilities = iwm::capabilities();

  explicit IwmDevice(Logger log, bool scaffold = false)
      : _log(std::move(log)), _scaffold(scaffold) {}

  bool open(const Options &options, std::string &error) {
    if (!_scaffold) {
      error = "IWM backend is a scaffold: Intel 3165 firmware and queues are not ported yet";
      return false;
    }
    _open = true;
    _log("backend iwm: scaffold mode, no radio hardware attached");

    // If a firmware directory was supplied, exercise the Stage 3 file-side
    // bring-up (header + TLV parse + logical alive/ready). This is still
    // hardware-free; it only reads the ucode file.
    if (!options.firmware_dir.empty()) {
      _bring_up = iwm::bring_up_from_file(iwm::regs::kDevice3165,
                                          options.firmware_dir);
      for (const auto &step : _bring_up.steps) _log("  " + step);
      if (!_bring_up.ok()) {
        error = "firmware bring-up failed: " + _bring_up.error;
        _open = false;
        return false;
      }
    }
    return true;
  }

  bool start_monitor(uint8_t channel, unsigned width_mhz, const uint8_t address[6]) {
    if (!_open) return false;
    _channel = channel;
    _width = width_mhz;
    if (address) std::copy(address, address + 6, _hw.begin());
    _log(std::string("iwm scaffold: listening on channel ") + std::to_string(channel) +
         " at " + std::to_string(width_mhz) + " MHz");
    return true;
  }

  bool set_channel(uint8_t channel, unsigned width_mhz) {
    if (!_open) return false;
    _channel = channel;
    _width = width_mhz;
    return true;
  }

  bool set_address(const uint8_t address[6]) {
    if (!_open || !address) return false;
    std::copy(address, address + 6, _hw.begin());
    return true;
  }

  bool transmit(const uint8_t *frame, size_t len, const TxRate &rate) {
    return transmit_slot(frame, len, rate, true) >= 0;
  }

  int transmit_slot(const uint8_t *frame, size_t len, const TxRate &rate, bool kick) {
    (void)frame;
    (void)len;
    (void)rate;
    (void)kick;
    if (!_open) return -1;
    ++_stats.submitted;
    ++_stats.completed;
    if (_on_tx) _on_tx(0, false); // scaffold never acknowledges a frame
    return 0;
  }

  void set_rx_handler(RxHandler handler) { _on_rx = std::move(handler); }
  void set_tx_status_handler(TxStatusHandler handler) { _on_tx = std::move(handler); }

  int poll() { return 0; }                 // no DMA rings yet
  void check_health() {}                   // nothing to check yet
  bool healthy() const { return _open; }

  const TxStats &tx_stats() const { return _stats; }
  uint8_t channel() const { return _channel; }
  unsigned width_mhz() const { return _width; }
  const std::array<uint8_t, 6> &hw_address() const { return _hw; }

  bool stop() {
    _open = false;
    return true;
  }

private:
  Logger _log;
  bool _scaffold = false;
  bool _open = false;
  uint8_t _channel = 0;
  unsigned _width = 20;
  std::array<uint8_t, 6> _hw{};
  TxStats _stats{};
  RxHandler _on_rx;
  TxStatusHandler _on_tx;
  iwm::BringUpResult _bring_up;
};
