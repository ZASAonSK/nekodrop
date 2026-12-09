// SPDX-License-Identifier: GPL-2.0-only
/* Phase 5: DMA page pool and ring-to-physical-page mapping for the 7000-series.
 *
 * Phase 4 produced the ring geometry and the doorbell write plans but locked
 * no memory. This file adds the missing piece: how many 4 KiB pages the rings
 * need, how they are carved into physically-contiguous segments, and a thin
 * AWE (AllocateUserPhysicalPages) pool that a real card can map into a user
 * view. The 7000-series FH engine takes 32-bit bus addresses, so every page
 * must be below 4 GiB; the pool reports that constraint to the caller.
 *
 * The layout planner is pure arithmetic and runs offline in the self-test.
 * The AWE pool lives in iwm_dma_pool.cpp and is only linked into the daemon;
 * it is invoked exclusively by --hw-probe, never by the scaffold. Locking
 * pages needs SeLockMemoryPrivilege and a bound regproxy driver on the card.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "iwm_dma.h"

namespace iwm::dma {

constexpr size_t kDmaPageBytes = 4096;

// One physically-contiguous DMA segment carved out of the page pool.
struct DmaSegment {
  const char *name = "";
  size_t bytes = 0;
  size_t pages = 0;        // number of 4 KiB pages
  size_t align_pages = 1;  // physical-contiguity requirement, in pages
  uint64_t pa = 0;         // first physical address (filled by the AWE pool)
  uint8_t *va = nullptr;   // user-mode view address (filled by the AWE pool)

  bool mapped() const { return pa != 0 && va != nullptr; }
};

struct RingLayout {
  std::vector<DmaSegment> segments;

  size_t total_pages() const {
    size_t n = 0;
    for (const auto &s : segments) n += s.pages;
    return n;
  }
  size_t total_bytes() const { return total_pages() * kDmaPageBytes; }

  std::string describe() const {
    std::string out;
    char line[160];
    for (const auto &s : segments) {
      std::snprintf(line, sizeof(line),
                    "  %-10s %8zu bytes  %3zu pages  align=%zu\n",
                    s.name, s.bytes, s.pages, s.align_pages);
      out += line;
    }
    std::snprintf(line, sizeof(line), "  total      %8zu pages (%zu KiB)\n",
                  total_pages(), total_bytes() / 1024);
    out += line;
    return out;
  }
};

namespace detail {
inline size_t pages_for(size_t bytes) {
  return (bytes + kDmaPageBytes - 1) / kDmaPageBytes;
}
} // namespace detail

// Pure planner: turn a ring geometry into the page segments a real port locks.
// Kept inline so the self-test exercises the exact arithmetic the daemon uses.
inline RingLayout plan_ring_layout(const RingGeometry &g = RingGeometry{}) {
  RingLayout out;
  // The TX circular buffer is one physically-contiguous block: CBBC points at
  // its base and the FH engine walks it linearly. 32 KiB = 8 adjacent pages.
  out.segments.push_back({"tx-ring", g.tx_ring_bytes,
                          detail::pages_for(g.tx_ring_bytes), 8});
  // RX status, RBD circular buffer and the receive buffers. The 7000-series
  // only needs page alignment for these; each 4 KiB RB is its own page.
  out.segments.push_back({"rx-rbd", g.rx_rbd_bytes,
                          detail::pages_for(g.rx_rbd_bytes), 1});
  out.segments.push_back({"rx-status", g.rx_status_bytes,
                          detail::pages_for(g.rx_status_bytes), 1});
  out.segments.push_back({"rx-buffers", g.rx_buffer_bytes * kRxRingEntries,
                          detail::pages_for(g.rx_buffer_bytes * kRxRingEntries), 1});
  return out;
}

// Adaptive planner (radio-bringup.md: "Allocate DMA memory below 4 GiB in
// adaptive batches ... and fall back to smaller rings when locked low memory
// is short, instead of failing the start. Log how many pages were found.")
//
// A user-mode AWE pool cannot promise a physically contiguous run long enough
// for the default 8-page TX ring (the 3165 probe measured longest run = 2).
// Rather than fail, shrink the number of TFD entries until the TX ring fits in
// the contiguous run the machine can actually supply. Each TFD is 128 bytes,
// so a 1-page TX ring still holds 32 entries; a 2-page ring holds 64.
// Returns the chosen geometry plus the layout; `chosen_tx_entries` is written
// back so the arm plan and logs report the real ring size.
struct AdaptiveLayout {
  RingLayout layout;
  RingGeometry geometry;
  size_t chosen_tx_entries = 0;
  size_t requested_tx_entries = 0;
  bool fell_back = false;
};

inline AdaptiveLayout plan_ring_layout_adaptive(size_t max_contiguous_pages,
                                                const RingGeometry &g = RingGeometry{}) {
  AdaptiveLayout out;
  out.geometry = g;
  out.requested_tx_entries = g.tx_ring_bytes / kTfdBytes; // 256 by default
  if (max_contiguous_pages == 0) max_contiguous_pages = 1;

  // Largest TFD count that fits the contiguous run, capped at the default and
  // never fewer than one TFD. Round down to whole pages for the byte size.
  size_t max_pages = max_contiguous_pages;
  if (max_pages > detail::pages_for(g.tx_ring_bytes)) max_pages = detail::pages_for(g.tx_ring_bytes);
  size_t entries = max_pages * kDmaPageBytes / kTfdBytes;
  if (entries == 0) entries = 1;
  if (entries > out.requested_tx_entries) entries = out.requested_tx_entries;
  out.chosen_tx_entries = entries;
  out.fell_back = entries < out.requested_tx_entries;

  out.geometry.tx_ring_bytes = detail::pages_for(entries * kTfdBytes) * kDmaPageBytes;
  out.layout = plan_ring_layout(out.geometry);
  // With a smaller ring the TX segment no longer insists on 8 pages: it asks
  // for exactly the pages it needs to stay contiguous.
  const size_t tx_pages = detail::pages_for(out.geometry.tx_ring_bytes);
  for (auto &s : out.layout.segments)
    if (std::strcmp(s.name, "tx-ring") == 0) s.align_pages = tx_pages;
  return out;
}

// Turns a mapped layout into the RX/TX arm plans from Phase 4. The physical
// addresses come from the pool; the shifted register values are unchanged.
inline DoorbellPlan arm_rx_from_layout(const RingLayout &layout) {
  const DmaSegment *status = nullptr, *rbd = nullptr;
  for (const auto &s : layout.segments) {
    if (std::strcmp(s.name, "rx-status") == 0) status = &s;
    if (std::strcmp(s.name, "rx-rbd") == 0) rbd = &s;
  }
  if (!status || !rbd || !status->mapped() || !rbd->mapped()) return DoorbellPlan{};
  return arm_rx(status->pa, rbd->pa);
}

inline DoorbellPlan arm_tx_from_layout(const RingLayout &layout) {
  for (const auto &s : layout.segments) {
    if (std::strcmp(s.name, "tx-ring") == 0 && s.mapped())
      return arm_tx(regs::CMD_QUEUE, s.pa);
  }
  return DoorbellPlan{};
}

// ---- AWE pool: declaration only, implemented in iwm_dma_pool.cpp ----
// The self-test never instantiates this class; it exercises plan_ring_layout
// directly. Declared here so main.cpp can drive --hw-probe.
class AweDmaPool {
public:
  AweDmaPool() = default;
  ~AweDmaPool();
  AweDmaPool(const AweDmaPool &) = delete;
  AweDmaPool &operator=(const AweDmaPool &) = delete;

  // Locks `pages` ordinary 4 KiB pages and maps them into one user view.
  // Needs SeLockMemoryPrivilege; on failure `error` explains why.
  bool init(size_t pages, std::string &error);
  // Largest run of physically-adjacent frames, in pages (diagnostic).
  size_t longest_run() const;
  // Carve a mapped layout out of the locked pages (best fit, largest first).
  bool map(RingLayout &layout, std::string &error);
  bool is_open() const { return _view != nullptr; }
  size_t pages_locked() const { return _pages.size(); }

private:
  uint8_t *_view = nullptr;
  std::vector<uintptr_t> _pages; // physical frame numbers (PFN), sorted
};

} // namespace iwm::dma
