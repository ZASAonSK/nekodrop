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

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "iwm_dma.h"

namespace iwm::dma {

constexpr size_t kDmaPageBytes = 4096;

// One CPU-addressable, physically-backed DMA buffer (user view + bus address).
struct DmaBuf {
  uint8_t *va = nullptr;
  uint64_t pa = 0;
  size_t size = 0;
  explicit operator bool() const { return va != nullptr; }
};

// One physically-contiguous DMA segment carved out of the page pool.
struct DmaSegment {
  const char *name = "";
  size_t bytes = 0;
  size_t pages = 0;        // number of 4 KiB pages
  size_t align_pages = 1;  // physical-contiguity requirement, in pages
  uint64_t pa = 0;         // first physical address (filled by the AWE pool)
  uint8_t *va = nullptr;   // user-mode view address (filled by the AWE pool)
  // Physical address of each 4 KiB page in this segment, in VA order. The AWE
  // view is virtually contiguous but backed by scattered physical frames, so
  // pa + i*4096 is only correct when the frames happen to be adjacent. RX RBD
  // tables must use the REAL per-page address or the uCode DMAs replies into
  // the wrong page (the cause of the intermittent "no command reply" bug).
  std::vector<uint64_t> phys_pages;

  bool mapped() const { return pa != 0 && va != nullptr; }
  // Real physical address of page i (0-based). Falls back to the contiguous
  // assumption only when phys_pages was not populated (offline self-tests).
  uint64_t page_pa(size_t i) const {
    if (i < phys_pages.size()) return phys_pages[i];
    return pa + static_cast<uint64_t>(i) * kDmaPageBytes;
  }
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

// Pure best-fit allocator over a sorted list of physical frame numbers (PFNs).
// Mirrors iwxradio/src/dma_runs.h: each segment needs `align_pages` physically
// adjacent frames, carved largest-first so an 8-page TX ring claims its run
// before the single-page RX buffers. Keep this offline-testable: selftest feeds
// it synthetic PFN lists (fragmented, contiguous, above-4 GiB) with no AWE.
// `starts[i]` is the index into `pfns` where segment i begins; -1 = no fit.
inline bool plan_segment_starts(const std::vector<uintptr_t> &pfns,
                                const RingLayout &layout,
                                std::vector<size_t> &starts,
                                std::string &error) {
  starts.assign(layout.segments.size(), SIZE_MAX);
  // Largest alignment first, stable so equal segments keep declaration order.
  std::vector<size_t> order(layout.segments.size());
  for (size_t i = 0; i < order.size(); ++i) order[i] = i;
  std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
    return layout.segments[a].align_pages > layout.segments[b].align_pages;
  });
  std::vector<bool> taken(pfns.size(), false);
  for (size_t idx : order) {
    const DmaSegment &seg = layout.segments[idx];
    // The leading `align_pages` frames must be physically adjacent; the rest
    // may be scattered, but NO frame in the whole segment may overlap one
    // already handed to a previous (larger-alignment) segment.
    const size_t need = std::min<size_t>(std::max<size_t>(1, seg.align_pages), seg.pages);
    size_t found = SIZE_MAX;
    for (size_t i = 0; i + seg.pages <= pfns.size(); ++i) {
      bool usable = true;
      for (size_t k = 0; k < seg.pages; ++k) {
        if (taken[i + k]) { usable = false; break; }           // no overlap
        if ((uint64_t(pfns[i + k]) << 12) > 0xFFFFFFFFull) { usable = false; break; } // 32-bit bus
        if (k < need && pfns[i + k] != pfns[i] + k) { usable = false; break; }      // contiguous head
      }
      if (usable) { found = i; break; }
    }
    if (found == SIZE_MAX) {
      error = std::string("no ") + std::to_string(seg.align_pages) +
              "-page contiguous run below 4 GiB for " + seg.name;
      return false;
    }
    starts[idx] = found;
    for (size_t k = 0; k < seg.pages; ++k) taken[found + k] = true;
  }
  return true;
}

// Count disjoint runs of `n` adjacent frames in a sorted PFN list.
inline size_t count_runs(const std::vector<uintptr_t> &pfns, size_t n) {
  if (!n || pfns.empty()) return 0;
  size_t count = 0, run = 1;
  for (size_t i = 1; i <= pfns.size(); ++i) {
    if (i < pfns.size() && pfns[i] == pfns[i - 1] + 1) {
      ++run;
    } else {
      count += run / n;
      run = 1;
    }
  }
  return count;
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

  // Locks up to `pages` ordinary 4 KiB pages and maps them into one user
  // view, failing below `min_pages`. Needs SeLockMemoryPrivilege.
  bool init(size_t pages, size_t min_pages, std::string &error);
  // Locks `pages` MORE frames and merges them into a freshly sorted view.
  // Only valid before map() (once segments are handed out frames may not move).
  bool grow(size_t pages, std::string &error);
  // Largest run of physically-adjacent frames, in pages (diagnostic).
  size_t longest_run() const;
  // How many disjoint runs of `n` adjacent frames exist.
  size_t runs_of(size_t n) const;
  // Whether the locked frames can satisfy every segment in `layout`, using the
  // exact same best-fit allocator as map() (dry run, no mapping side effects).
  bool fits(const RingLayout &layout, std::string &error) const;
  // Carve a layout out of the already-mapped view (best fit, largest first).
  // remap_view() mapped every frame in physical order, so this only records
  // each segment's va/pa -- like iwxradio's DmaPool::alloc(), it must NOT call
  // MapUserPhysicalPages again (a second map of live AWE pages fails).
  bool map(RingLayout &layout, std::string &error);
  // Physical RAM Windows currently has free, in bytes (0 if unknown).
  static uint64_t available_bytes();
  bool is_open() const { return _view != nullptr; }
  size_t pages_locked() const { return _pages.size(); }

private:
  // Rebuild the user view after init/grow: unmap, resize, re-sort, re-map.
  bool remap_view(std::string &error);
  void release_all();

  uint8_t *_view = nullptr;
  std::vector<uintptr_t> _pages; // physical frame numbers (PFN), sorted
  size_t _mapped_pages = 0;      // count the live view was mapped with
  bool _mapped = false;          // map() handed out segments; grow() now forbidden
};

} // namespace iwm::dma
