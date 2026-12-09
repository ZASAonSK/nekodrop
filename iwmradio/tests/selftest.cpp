// SPDX-License-Identifier: GPL-2.0-only
/* Offline checks for the 3165 scaffold: backend contract, capabilities and
 * the guard that keeps the daemon from claiming to drive hardware. */
#include <cstdio>
#include <string>

#include "iwm_device.h"

int main() {
  static_assert(radio::check_backend_contract<IwmDevice>(), "iwm backend contract");
  static_assert(!IwmDevice::kCapabilities.supports_station &&
                    !IwmDevice::kCapabilities.supports_umac_scan &&
                    !IwmDevice::kCapabilities.supports_rx_ba &&
                    !IwmDevice::kCapabilities.supports_aggregate &&
                    !IwmDevice::kCapabilities.supports_country_notice &&
                    !IwmDevice::kCapabilities.enforces_passive_channel,
                "the scaffold must not claim capabilities it has not ported");
  static_assert(radio::validate_capabilities(IwmDevice::kCapabilities), "iwm capabilities invalid");

  int failed = 0;
  auto check = [&](bool ok, const char *what) {
    if (!ok) {
      std::fprintf(stderr, "FAIL: %s\n", what);
      ++failed;
    }
  };

  std::string error;
  IwmDevice real([](const std::string &) {}, false);
  check(!real.open(RadioOpenOptions{}, error), "scaffold must refuse real hardware");
  check(error.find("scaffold") != std::string::npos, "refusal must explain why");

  IwmDevice fake([](const std::string &) {}, true);
  check(fake.open(RadioOpenOptions{}, error), "scaffold mode must open");
  const uint8_t addr[6] = {1, 2, 3, 4, 5, 6};
  check(fake.start_monitor(149, 80, addr), "scaffold start_monitor");
  check(fake.channel() == 149 && fake.width_mhz() == 80, "scaffold channel/width");
  check(fake.healthy(), "scaffold healthy");
  check(fake.stop(), "scaffold stop");

  std::printf("iwm scaffold self-test: %s\n", failed ? "FAILED" : "ok");
  return failed ? 1 : 0;
}
