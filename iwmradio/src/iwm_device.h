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

#include "radio_backend.h"

namespace iwm {

constexpr RadioCapabilities capabilities() {
  RadioCapabilities c{};
  c.backend = "iwm";
  c.max_tx_window = radio::kDefaultTxWindow;
  return c;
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
    (void)options;
    if (!_scaffold) {
      error = "IWM backend is a scaffold: Intel 3165 firmware and queues are not ported yet";
      return false;
    }
    _open = true;
    _log("backend iwm: scaffold mode, no radio hardware attached");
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
};
