// SPDX-License-Identifier: GPL-2.0-only
/* Offline checks for the 3165 scaffold: backend contract, capabilities, the
 * guard against driving hardware, and the Stage 3 firmware/bring-up parser. */
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "iwm_device.h"

namespace {

// Builds a minimal but valid itlwm firmware container entirely in memory:
// 88-byte header + one SEC_RT TLV. Keeps the self-test independent of files.
std::vector<uint8_t> minimal_firmware() {
  std::vector<uint8_t> b(88 + 8 + 4, 0);
  auto put32 = [&](size_t off, uint32_t v) {
    b[off] = v & 0xFF; b[off + 1] = (v >> 8) & 0xFF;
    b[off + 2] = (v >> 16) & 0xFF; b[off + 3] = (v >> 24) & 0xFF;
  };
  put32(4, iwm::kIwmTlvUcodeMagic);           // magic "IWL\n"
  const char *human = "self-test fw";
  std::memcpy(b.data() + 8, human, std::strlen(human));
  put32(72, (17u << 24) | (8u << 8) | 2u);    // ver: major=17, api=8, serial=2
  put32(76, 1234);                            // build
  put32(88, static_cast<uint32_t>(iwm::UcodeTlv::SecRt)); // TLV type (first!)
  put32(92, 4);                               // TLV length
  return b;
}

} // namespace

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

  // --- Stage 3: firmware container parsing ---
  auto fw = minimal_firmware();
  iwm::FwImage image;
  check(iwm::parse_firmware(fw, image, error), "valid firmware parses");
  check(image.valid() && image.human == "self-test fw", "human-readable string");
  check(image.version.major == 17 && image.version.api == 8,
        "version word decoded major/api");
  check(image.tlv_count() == 1, "one TLV counted");
  check(image.find(iwm::UcodeTlv::SecRt) != nullptr, "SEC_RT TLV found");

  // Corrupt cases must be rejected with an explanation.
  auto bad = fw;
  bad[4] = 0; // break magic
  check(!iwm::parse_firmware(bad, image, error) && error.find("magic") != std::string::npos,
        "bad magic rejected");
  bad = fw;
  bad[0] = 1; // first word not zero
  check(!iwm::parse_firmware(bad, image, error), "nonzero first word rejected");
  bad.assign(40, 0); // too short
  check(!iwm::parse_firmware(bad, image, error), "short image rejected");

  // --- Stage 3: bring-up state machine (file-only, no hardware) ---
  auto br = iwm::bring_up_from_file(iwm::regs::kDevice3165, "");
  check(br.state == iwm::BringUp::Failed, "bring-up with no file path fails");
  check(iwm::firmware_name_for_device(iwm::regs::kDevice3165) != nullptr,
        "3165 has a firmware name");
  check(iwm::firmware_name_for_device(iwm::regs::kDevice3168) != nullptr,
        "3168 has a firmware name");
  check(iwm::firmware_name_for_device(0x9999) == nullptr,
        "unknown device has no firmware name");
  check(iwm::regs::supported_device(iwm::regs::kDevice3165) &&
        !iwm::regs::supported_device(0x9999), "device ID filter");
  check(iwm::regs::device_name(iwm::regs::kDevice3165) != nullptr, "device name lookup");

  std::printf("iwm scaffold self-test: %s\n", failed ? "FAILED" : "ok");
  return failed ? 1 : 0;
}
