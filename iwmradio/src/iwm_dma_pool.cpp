// SPDX-License-Identifier: GPL-2.0-only
/* Phase 5: AWE page pool for the iwm daemon. Compiled only into the daemon,
 * never the offline self-test. Mirrors iwxradio/src/dma.cpp's documented AWE
 * approach: SeLockMemoryPrivilege + AllocateUserPhysicalPages + a physically
 * ordered user view, including the grow loop that finds contiguous runs on
 * long-running, fragmented PCs. The 7000-series FH engine uses 32-bit bus
 * addresses, so frames above 4 GiB are filtered out. */
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cstring>

#include "iwm_dma_pool.h"

namespace iwm::dma {
namespace {

bool enable_lock_memory() {
  HANDLE token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token))
    return false;
  TOKEN_PRIVILEGES priv{};
  priv.PrivilegeCount = 1;
  priv.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
  const bool found =
      LookupPrivilegeValueW(nullptr, L"SeLockMemoryPrivilege", &priv.Privileges[0].Luid);
  if (found) AdjustTokenPrivileges(token, FALSE, &priv, 0, nullptr, nullptr);
  const bool ok = found && GetLastError() == ERROR_SUCCESS;
  CloseHandle(token);
  return ok;
}

// A 7000-series bus address is 32 bits. Return the frames whose physical
// address lands at or above 4 GiB and free them back to Windows immediately;
// keeping them locked but unused would leak AWE pages across grow() rounds.
std::vector<uintptr_t> drop_above_4g(std::vector<uintptr_t> &pfns) {
  std::vector<uintptr_t> high;
  auto keep = pfns.begin();
  for (auto it = pfns.begin(); it != pfns.end(); ++it) {
    if ((uint64_t(*it) << 12) > 0xFFFFFFFFull) high.push_back(*it);
    else *keep++ = *it;
  }
  pfns.erase(keep, pfns.end());
  if (!high.empty()) {
    ULONG_PTR n = high.size();
    FreeUserPhysicalPages(GetCurrentProcess(), &n, high.data());
  }
  return high;
}

uint64_t last_error_code() { return static_cast<uint64_t>(GetLastError()); }

} // namespace

AweDmaPool::~AweDmaPool() { release_all(); }

void AweDmaPool::release_all() {
  if (_view) {
    MapUserPhysicalPages(_view, _mapped_pages, nullptr);
    VirtualFree(_view, 0, MEM_RELEASE);
    _view = nullptr;
  }
  if (!_pages.empty()) {
    ULONG_PTR count = _pages.size();
    FreeUserPhysicalPages(GetCurrentProcess(), &count, _pages.data());
    _pages.clear();
  }
  _mapped = false;
  _mapped_pages = 0;
}

bool AweDmaPool::remap_view(std::string &error) {
  // Unmap the OLD view with the size it was mapped at. grow() appends to
  // _pages before calling us, so _pages.size() is already the new size here.
  if (_view) {
    MapUserPhysicalPages(_view, _mapped_pages, nullptr);
    VirtualFree(_view, 0, MEM_RELEASE);
    _view = nullptr;
  }
  std::sort(_pages.begin(), _pages.end());
  if (_pages.empty()) { error = "no lockable pages below 4 GiB"; return false; }
  _view = static_cast<uint8_t *>(
      VirtualAlloc(nullptr, _pages.size() * kDmaPageBytes,
                   MEM_RESERVE | MEM_PHYSICAL, PAGE_READWRITE));
  if (!_view) {
    error = "VirtualAlloc(MEM_PHYSICAL) failed (" + std::to_string(last_error_code()) + ")";
    return false;
  }
  if (!MapUserPhysicalPages(_view, _pages.size(), _pages.data())) {
    error = "MapUserPhysicalPages failed (" + std::to_string(last_error_code()) + ")";
    VirtualFree(_view, 0, MEM_RELEASE);
    _view = nullptr;
    return false;
  }
  _mapped_pages = _pages.size();
  return true;
}

bool AweDmaPool::init(size_t pages, size_t min_pages, std::string &error) {
  if (!pages || !min_pages) { error = "zero pages requested"; return false; }
  if (!enable_lock_memory()) {
    error = "SeLockMemoryPrivilege not held: run elevated with the Lock Pages "
            "in Memory privilege assigned (the probe will still read CSR)";
    return false;
  }
  std::vector<uintptr_t> frames(pages, 0);
  ULONG_PTR count = static_cast<ULONG_PTR>(pages);
  if (!AllocateUserPhysicalPages(GetCurrentProcess(), &count, frames.data())) {
    error = "AllocateUserPhysicalPages failed (want " + std::to_string(pages) +
            " pages, err " + std::to_string(last_error_code()) + ")";
    return false;
  }
  frames.resize(count);
  frames.erase(std::remove(frames.begin(), frames.end(), 0ul), frames.end());
  drop_above_4g(frames);
  if (frames.size() < min_pages) {
    error = "only " + std::to_string(frames.size()) + " lockable 4 KiB pages "
            "below 4 GiB (" + std::to_string(min_pages) + " needed)";
    ULONG_PTR n = frames.size();
    if (n) FreeUserPhysicalPages(GetCurrentProcess(), &n, frames.data());
    return false;
  }
  _pages = std::move(frames);
  return remap_view(error);
}

bool AweDmaPool::grow(size_t pages, std::string &error) {
  if (!_view) { error = "AWE pool not initialised"; return false; }
  if (_mapped) { error = "cannot grow after segments were mapped"; return false; }
  std::vector<uintptr_t> more(pages, 0);
  ULONG_PTR count = static_cast<ULONG_PTR>(pages);
  if (!AllocateUserPhysicalPages(GetCurrentProcess(), &count, more.data()) || !count) {
    error = "no more lockable pages (" + std::to_string(last_error_code()) + ")";
    return false;
  }
  more.resize(count);
  more.erase(std::remove(more.begin(), more.end(), 0ul), more.end());
  drop_above_4g(more);
  // Keep already-locked frames; remap_view() sorts and merges the union.
  _pages.insert(_pages.end(), more.begin(), more.end());
  return remap_view(error);
}

size_t AweDmaPool::longest_run() const {
  size_t best = 0, run = 0;
  for (size_t i = 0; i < _pages.size(); ++i) {
    if (i && _pages[i] == _pages[i - 1] + 1) {
      ++run;
    } else {
      run = 1;
    }
    best = std::max(best, run);
  }
  return best;
}

size_t AweDmaPool::runs_of(size_t n) const { return detail::count_runs(_pages, n); }

bool AweDmaPool::fits(const RingLayout &layout, std::string &error) const {
  if (!_view) { error = "AWE pool not initialised"; return false; }
  std::vector<size_t> starts;
  return detail::plan_segment_starts(_pages, layout, starts, error);
}

bool AweDmaPool::map(RingLayout &layout, std::string &error) {
  if (!_view) { error = "AWE pool not initialised"; return false; }
  std::vector<size_t> starts;
  if (!detail::plan_segment_starts(_pages, layout, starts, error)) return false;
  // remap_view() already mapped ALL frames into the view in physical order:
  // virtual page `at` is backed by physical frame `_pages[at]`. Mirroring
  // iwxradio's DmaPool::alloc(), recording va/pa is all that is needed. A
  // second MapUserPhysicalPages() of a live AWE region fails with ERROR_INVALID
  //_PARAMETER, which is what the previous revision hit on the 3165 machine.
  for (size_t idx = 0; idx < layout.segments.size(); ++idx) {
    DmaSegment &seg = layout.segments[idx];
    const size_t at = starts[idx];
    seg.va = _view + at * kDmaPageBytes;
    seg.pa = static_cast<uint64_t>(_pages[at]) << 12;
    // Record the real physical frame behind every virtual page: AWE view pages
    // are contiguous in VA but backed by scattered PFNs. Consumers that build
    // hardware DMA tables (RX RBD) must use these, not pa + i*4096.
    seg.phys_pages.clear();
    seg.phys_pages.reserve(seg.pages);
    for (size_t p = 0; p < seg.pages; ++p)
      seg.phys_pages.push_back(static_cast<uint64_t>(_pages[at + p]) << 12);
    std::memset(seg.va, 0, seg.bytes);
  }
  _mapped = true;
  return true;
}

uint64_t AweDmaPool::available_bytes() {
  MEMORYSTATUSEX m{};
  m.dwLength = sizeof(m);
  return GlobalMemoryStatusEx(&m) ? m.ullAvailPhys : 0;
}

} // namespace iwm::dma
