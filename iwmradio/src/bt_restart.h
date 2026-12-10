// SPDX-License-Identifier: GPL-2.0-only
#pragma once
// Intel AC 3165/3168 combo cards: once the Wi-Fi firmware runs, the card's
// Bluetooth function stops advertising (WinRT publisher status "Waiting"),
// so the PC can never wake an iPhone. Restarting the Bluetooth USB device
// (Intel, VID 8087) after bring-up brings advertising back. The radio runs
// under the service's account, which may restart devices.
#include <cstdio>
#include <functional>
#include <string>
#include <thread>

using BtLog = std::function<void(const std::string &)>;

inline std::string run_capture(const std::string &cmd) {
  std::string out;
  FILE *p = _popen(cmd.c_str(), "r");
  if (!p) return out;
  char buf[512];
  while (std::fgets(buf, sizeof(buf), p)) out += buf;
  _pclose(p);
  return out;
}

inline void restart_intel_bluetooth(const BtLog &log_line) {
  const std::string pnputil = "%SystemRoot%\\System32\\pnputil.exe";
  const std::string list =
      run_capture(pnputil + " /enum-devices /class Bluetooth /connected 2>&1");
  size_t at = 0;
  while ((at = list.find("USB\\VID_8087&", at)) != std::string::npos) {
    size_t end = list.find_first_of("\r\n", at);
    std::string id = list.substr(at, end == std::string::npos ? std::string::npos : end - at);
    while (!id.empty() && (id.back() == ' ' || id.back() == '\t')) id.pop_back();
    // Skip child interfaces (e.g. USB\VID_8087&PID_0AA7&MI_00\...).
    if (id.find("&MI_") != std::string::npos) { at = end; continue; }
    log_line("bluetooth: restarting " + id + " so it advertises again");
    std::string r = run_capture(pnputil + " /restart-device \"" + id + "\" 2>&1");
    for (char &c : r) if (c == '\r' || c == '\n') c = ' ';
    log_line("bluetooth: pnputil said: " + r.substr(0, 200));
    return;
  }
  log_line("bluetooth: no Intel Bluetooth device to restart");
}

inline void restart_intel_bluetooth_async(BtLog log) {
  std::thread([log] {
    try { restart_intel_bluetooth(log); } catch (...) {}
  }).detach();
}
