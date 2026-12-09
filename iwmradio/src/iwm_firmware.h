// SPDX-License-Identifier: GPL-2.0-only
/* Firmware container reader for the Intel 7000-series (3165/3168).
 *
 * The images shipped by ForbiddenItlwm (itlwm/firmware/iwm-7265-17,
 * iwm-3168-29) are NOT Linux iwlwifi .ucode files. They use itlwm's
 * `struct iwm_tlv_ucode_header` from if_iwmreg.h:
 *
 *   uint32 zero;                  // must be 0
 *   uint32 magic;                 // IWM_TLV_UCODE_MAGIC == 0x0a4c5749 ("IWL\n")
 *   uint8  human_readable[64];    // NUL-padded ASCII description
 *   uint32 ver;                   // major/minor/API/serial
 *   uint32 build;
 *   uint64 ignore;
 *   uint8  data[];                // TLVs start here (offset 88)
 *
 * Each TLV is { uint32 type; uint32 length; uint8 payload[length]; },
 * padded to a 4-byte boundary. (Note: type comes FIRST in itlwm, unlike
 * the Linux iwlwifi layout.)
 *
 * Stage 3 scaffold: we validate the header, decode the version word and
 * walk/count TLVs so a firmware file can be verified offline. Uploading
 * sections to the card needs the FH DMA and the alive/ready handshake,
 * which are deliberately NOT implemented here.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "iwm_regs.h"

namespace iwm {

constexpr uint32_t kIwmTlvUcodeMagic = 0x0A4C5749u; // "IWL\n"
constexpr size_t kFwHeaderSize = 88; // zero+magic+64+ver+build+ignore

// TLV types from itlwm/if_iwmreg.h (exact #define values). An earlier version
// of this table was off by one: SEC_RT was 18 (really FLAGS) and SEC_INIT was
// 19 (really SEC_RT), so we uploaded the runtime ucode but NEVER the INIT
// ucode -- which is why the card reached ALIVE yet ignored host commands.
enum class UcodeTlv : uint32_t {
  ProbeMaxLen = 6,
  Pan = 7,
  Flags = 18,
  SecRt = 19,          // IWM_UCODE_TLV_SEC_RT   -> runtime ucode
  SecInit = 20,        // IWM_UCODE_TLV_SEC_INIT  -> INIT ucode (needed for cmds)
  SecWowlan = 21,
  DefCalib = 22,
  PhySku = 23,
  SecureSecRt = 24,
  SecureSecInit = 25,
  NumOfCpu = 27,
  ApiChangesSet = 29,
  EnabledCapabilities = 30,
  Paging = 32,
  SecRtUsniffer = 34,
  FwVersion = 36,
  CmdVersions = 48,
};

// UCODE_API bits we actually consume (itlwm if_iwmreg.h).
constexpr uint32_t kUcodeApiStaType = 1u << 30;
// UCODE_CAPA bits used while choosing legacy vs DQA queues.
constexpr uint32_t kUcodeCapaDqa = 1u << 12;

// Version word bit fields (IWM_UCODE_MAJOR/MINOR/API/SERIAL).
struct FwVersion {
  uint32_t major;
  uint32_t minor;
  uint32_t api;
  uint32_t serial;
};

struct FwTlv {
  uint32_t type = 0;
  uint32_t length = 0;
  const uint8_t *payload = nullptr;
};

struct CalibConfig {
  uint32_t flow_trigger = 0;
  uint32_t event_trigger = 0;
};

struct FwImage {
  std::vector<uint8_t> bytes;   // owns the buffer; TLV pointers point into it
  std::string human;            // human_readable description
  FwVersion version{};
  uint32_t build = 0;
  std::vector<FwTlv> tlvs;
  // Parsed TLVs needed by the init sequence. Values are raw little-endian
  // decoded, matching itlwm's iwm_read_firmware().
  uint32_t phy_config = 0;                    // UCODE_TLV_PHY_SKU
  uint32_t api_flags = 0;                     // API_CHANGES_SET index 0
  uint32_t capa_flags[2] = {0, 0};            // ENABLED_CAPABILITIES indexes
  CalibConfig default_calib[4];               // DEF_CALIB, indexed by ucode type

  bool valid() const { return !bytes.empty(); }
  size_t tlv_count() const { return tlvs.size(); }

  const FwTlv *find(UcodeTlv type) const {
    for (const auto &t : tlvs)
      if (t.type == static_cast<uint32_t>(type)) return &t;
    return nullptr;
  }
};

inline uint32_t rd32(const uint8_t *p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

inline size_t roundup4(size_t n) { return (n + 3u) & ~size_t(3u); }

inline FwVersion decode_version(uint32_t v) {
  // iwm: major 24:31, minor 16:23, api 8:15, serial 0:7.
  return FwVersion{(v >> 24) & 0xFF, (v >> 16) & 0xFF, (v >> 8) & 0xFF, v & 0xFF};
}

// Parses an itlwm firmware container. Returns false and fills `error` for a
// malformed header. TLV walking is best-effort: we stop at the first
// truncated record (the real driver does the same) but keep the image valid.
inline bool parse_firmware(const std::vector<uint8_t> &buffer, FwImage &out,
                           std::string &error) {
  out = FwImage{};
  if (buffer.size() < kFwHeaderSize) {
    error = "firmware image shorter than header";
    return false;
  }
  if (rd32(buffer.data()) != 0) {
    error = "firmware first word is not zero";
    return false;
  }
  if (rd32(buffer.data() + 4) != kIwmTlvUcodeMagic) {
    error = "firmware magic is not IWL";
    return false;
  }
  out.bytes = buffer;

  // human_readable[64] at offset 8, NUL-padded.
  const uint8_t *hr = buffer.data() + 8;
  size_t hlen = 0;
  while (hlen < 64 && hr[hlen] != 0) ++hlen;
  out.human.assign(reinterpret_cast<const char *>(hr), hlen);

  out.version = decode_version(rd32(buffer.data() + 72)); // ver
  out.build = rd32(buffer.data() + 76);                    // build

  // TLVs start at offset 88.
  size_t off = kFwHeaderSize;
  while (off + 8 <= out.bytes.size()) {
    const uint32_t type = rd32(out.bytes.data() + off);
    const uint32_t length = rd32(out.bytes.data() + off + 4);
    off += 8;
    if (length > out.bytes.size() - off) break; // truncated; stop
    const uint8_t *tlv = out.bytes.data() + off;
    out.tlvs.push_back({type, length, tlv});
    auto le32 = [&](size_t p) -> uint32_t {
      return length >= p + 4 ? rd32(tlv + p) : 0;
    };
    switch (static_cast<UcodeTlv>(type)) {
    case UcodeTlv::PhySku:
      if (length >= 4) out.phy_config = le32(0);
      break;
    case UcodeTlv::ApiChangesSet:
      // struct iwm_ucode_api { api_index, api_flags }; we only need index 0.
      if (length >= 8 && le32(0) == 0) out.api_flags = le32(4);
      break;
    case UcodeTlv::EnabledCapabilities: {
      const uint32_t idx = length >= 4 ? le32(0) : 0;
      if (length >= 8 && idx < 2) out.capa_flags[idx] = le32(4);
      break;
    }
    case UcodeTlv::DefCalib:
      // struct iwm_tlv_calib_data { ucode_type, flow_trigger, event_trigger }.
      if (length >= 12) {
        const uint32_t type_idx = le32(0);
        if (type_idx < 4) {
          out.default_calib[type_idx].flow_trigger = le32(4);
          out.default_calib[type_idx].event_trigger = le32(8);
        }
      }
      break;
    default:
      break;
    }
    const size_t step = roundup4(length);
    if (step > out.bytes.size() - off) break;   // missing tail padding
    off += step;
  }
  return true;
}

// Reads a firmware file and parses it.
inline bool load_firmware_file(const std::string &path, FwImage &out,
                               std::string &error) {
  FILE *f = std::fopen(path.c_str(), "rb");
  if (!f) {
    error = "cannot open firmware: " + path;
    return false;
  }
  std::vector<uint8_t> buffer;
  uint8_t chunk[4096];
  size_t n;
  while ((n = std::fread(chunk, 1, sizeof(chunk), f)) > 0)
    buffer.insert(buffer.end(), chunk, chunk + n);
  std::fclose(f);
  return parse_firmware(buffer, out, error);
}

// Filename for a given 7000-series PCI device ID.
inline const char *firmware_name_for_device(uint16_t device_id) {
  switch (device_id) {
  case 0x3165: // 7265D / AC 3165
  case 0x7265:
    return "iwm-7265-17";
  case regs::kDevice3168: // AC 3168 (PCI 8086:24FB)
    return "iwm-3168-29";
  default:
    return nullptr;
  }
}

// Load the firmware container matching `device_id` from `dir` into `out`.
inline bool load_firmware_for(uint16_t device_id, const std::string &dir,
                              FwImage &out, std::string &error) {
  const char *name = firmware_name_for_device(device_id);
  if (!name) { error = "no firmware for device"; return false; }
  const std::string path = dir.empty() ? std::string(name) : dir + "/" + name;
  return load_firmware_file(path, out, error);
}

} // namespace iwm
