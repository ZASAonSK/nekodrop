// SPDX-License-Identifier: GPL-2.0-only
/* Next-phase bring-up skeleton: firmware upload planning for the 7000-series.
 *
 * Stage 3 taught us to parse the itlwm firmware container (iwm_firmware.h);
 * this file turns a parsed FwImage into an ORDERED UPLOAD PLAN -- the list of
 * host-DRAM -> device-SRAM DMA transfers a real port replays before setting
 * OS_ALIVE. It is deliberately a pure planner: no headers are written, no
 * hardware is touched, and it runs in the offline self-test. A real port feeds
 * each UploadChunk to the FH DMA engine via HwAccess.
 *
 * Why a plan instead of a live upload: the 3165 probe showed user-mode AWE
 * cannot supply the contiguous pages a live TX ring needs, and the card has no
 * firmware running (GP_CNTRL clock/init = 0), so an alive handshake cannot be
 * reached yet. Locking in a reviewable upload plan is the piece that can be
 * verified now and reused when kernel-mode/scatter-gather DMA lands.
 *
 * itlwm reference: iwm_load_ucode() / iwm_init_fw_sec() walk the TLVs, copy
 * SEC_RT (runtime) and SEC_INIT (init) sections into the target's SRAM at
 * per-section addresses, 4-byte aligned, then hand off to theAlive flow. */
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "iwm_firmware.h"

namespace iwm::upload {

// One host->device copy the FH engine would perform.
struct UploadChunk {
  uint32_t target_addr = 0;      // device SRAM destination (4-byte aligned)
  uint32_t length = 0;           // bytes in this chunk
  size_t source_offset = 0;      // offset into FwImage.bytes
  const char *section = "";      // "SEC_RT" / "SEC_INIT" / "TLV"
};

struct UploadPlan {
  std::vector<UploadChunk> chunks;
  uint32_t base_addr = 0;        // SRAM load base used for this image
  size_t total_bytes = 0;

  std::string describe() const {
    std::string s;
    char line[192];
    std::snprintf(line, sizeof(line), "  upload base=0x%08X chunks=%zu bytes=%zu\n",
                  base_addr, chunks.size(), total_bytes);
    s += line;
    for (const auto &c : chunks) {
      std::snprintf(line, sizeof(line),
                    "    %-8s target=0x%08X len=%6u src=%6zu\n",
                    c.section, c.target_addr, c.length, c.source_offset);
      s += line;
    }
    return s;
  }
};

// SRAM load base for the 7000 series (IWM_LOAD_BASE in if_iwmreg.h). Chosen
// as the canonical anchor; a real port reads it back from the alive response.
constexpr uint32_t kLoadBase = 0x40000000u;

// Max bytes per single FH DMA transfer. The 7000-series descriptor length
// field is 12 bits (see iwm_dma.h TfdTb::encode_hi_len); chunk large TLVs so
// every transfer stays within one descriptor.
constexpr uint32_t kMaxChunkBytes = 0x0FFFu;

inline const char *section_name(uint32_t tlv_type) {
  switch (static_cast<UcodeTlv>(tlv_type)) {
  case UcodeTlv::SecRt:    return "SEC_RT";
  case UcodeTlv::SecInit:  return "SEC_INIT";
  case UcodeTlv::SecWowlan:return "SEC_WOWLAN";
  default:                 return "TLV";
  }
}

// Builds the upload plan from a parsed image. Sections are emitted in TLV
// order (the order the driver walks them). Each TLV payload is split into
// <= kMaxChunkBytes chunks; device addresses advance by 4-byte-aligned lengths
// from `base`. The TLV's own 8-byte header is NOT copied -- only its payload,
// matching itlwm's iwm_init_fw_sec() which uploads section contents.
inline bool build_upload_plan(const FwImage &image, UploadPlan &out,
                              uint32_t base = kLoadBase) {
  out = UploadPlan{};
  if (!image.valid()) return false;
  out.base_addr = base;
  uint32_t cursor = base;
  for (const auto &t : image.tlvs) {
    // Only memory sections are uploaded; metadata TLVs (version, PHY SKU,
    // antenna masks, ...) are parsed by the driver but not DMA'd to SRAM.
    const bool is_section =
        t.type == static_cast<uint32_t>(UcodeTlv::SecRt) ||
        t.type == static_cast<uint32_t>(UcodeTlv::SecInit) ||
        t.type == static_cast<uint32_t>(UcodeTlv::SecWowlan) ||
        t.type == static_cast<uint32_t>(UcodeTlv::SecRtUsniffer);
    if (!is_section || t.length == 0 || t.payload == nullptr) continue;

    const char *name = section_name(t.type);
    size_t sent = 0;
    while (sent < t.length) {
      const uint32_t take = static_cast<uint32_t>(
          std::min<size_t>(kMaxChunkBytes, t.length - sent));
      out.chunks.push_back({cursor, take,
                            static_cast<size_t>(t.payload - image.bytes.data()) + sent,
                            name});
      cursor += iwm::roundup4(take); // sections stay 4-byte aligned in SRAM
      sent += take;
    }
    out.total_bytes += t.length;
  }
  // An image with no uploadable section still yields a valid (empty) plan --
  // callers decide whether that is an error for their firmware variant.
  return true;
}

// Validates a plan for internal consistency. Pure: no hardware. Used by the
// self-test so any future edit to chunking/alignment that breaks the contract
// fails in CI.
inline bool validate_plan(const UploadPlan &p, const FwImage &image,
                          std::string &error) {
  uint32_t expected = p.base_addr;
  for (const auto &c : p.chunks) {
    if ((c.target_addr & 3u) != 0) {
      error = "chunk target not 4-byte aligned"; return false;
    }
    if (c.target_addr != expected) {
      error = "chunk addresses not contiguous"; return false;
    }
    if (c.length == 0 || c.length > kMaxChunkBytes) {
      error = "chunk length out of descriptor range"; return false;
    }
    if (c.source_offset + c.length > image.bytes.size()) {
      error = "chunk source exceeds firmware image"; return false;
    }
    expected = c.target_addr + iwm::roundup4(c.length);
  }
  if (p.total_bytes == 0) {
    error = "plan uploaded no bytes"; return false;
  }
  return true;
}

} // namespace iwm::upload
