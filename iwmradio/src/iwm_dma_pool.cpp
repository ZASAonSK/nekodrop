// SPDX-License-Identifier: GPL-2.0-only
/* Phase 5: AWE page pool for the iwm daemon. Compiled only into the daemon,
 * never the offline self-test. Mirrors iwxradio/src/dma.cpp's documented AWE
 * approach: SeLockMemoryPrivilege + AllocateUserPhysicalPages + a physically
 * ordered user view. The 7000-series FH engine uses 32-bit bus addresses, so
 * frames above 4 GiB are rejected (DmaPool exposes the same constraint). */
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

} // namespace

AweDmaPool::~AweDmaPool() {
  if (_view) {
    // Unmap every page before freeing; VirtualFree(MEM_PHYSICAL) alone is not
    // enough. MapUserPhysicalPages with nullptr releases the mapping.
    MapUserPhysicalPages(_view, _pages.size(), nullptr);
    VirtualFree(_view, 0, MEM_RELEASE);
    _view = nullptr;
  }
  if (!_pages.empty()) {
    ULONG_PTR count = _pages.size();
    FreeUserPhysicalPages(GetCurrentProcess(), &count, _pages.data());
    _pages.clear();
  }
}

bool AweDmaPool::init(size_t pages, std::string &error) {
  if (!pages) { error = "zero pages requested"; return false; }
  if (!enable_lock_memory()) {
    error = "SeLockMemoryPrivilege not held: run elevated with the Lock Pages "
            "in Memory privilege assigned (the probe will still read CSR)";
    return false;
  }
  _pages.assign(pages, 0);
  ULONG_PTR count = static_cast<ULONG_PTR>(pages);
  if (!AllocateUserPhysicalPages(GetCurrentProcess(), &count, _pages.data())) {
    error = "AllocateUserPhysicalPages failed (want " + std::to_string(pages) +
            " pages): not enough locked memory / privilege";
    _pages.clear();
    return false;
  }
  _pages.resize(count);
  _pages.erase(std::remove(_pages.begin(), _pages.end(), 0ul), _pages.end());
  // A 7000-series FH engine only has 32-bit bus addresses. Windows may hand
  // us frames above 4 GiB; filter them by mapping only below that line later.
  std::sort(_pages.begin(), _pages.end());

  _view = static_cast<uint8_t *>(
      VirtualAlloc(nullptr, _pages.size() * kDmaPageBytes,
                   MEM_RESERVE | MEM_PHYSICAL, PAGE_READWRITE));
  if (!_view) {
    error = "VirtualAlloc(MEM_PHYSICAL) failed";
    ULONG_PTR drop = _pages.size();
    FreeUserPhysicalPages(GetCurrentProcess(), &drop, _pages.data());
    _pages.clear();
    return false;
  }
  return true;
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

bool AweDmaPool::map(RingLayout &layout, std::string &error) {
  if (!_view) { error = "AWE pool not initialised"; return false; }
  // Largest contiguous segment first, so an 8-page TX ring gets a real run.
  std::vector<DmaSegment *> order;
  for (auto &s : layout.segments) order.push_back(&s);
  std::sort(order.begin(), order.end(), [](const DmaSegment *a, const DmaSegment *b) {
    return a->align_pages > b->align_pages;
  });
  size_t used = 0;
  for (DmaSegment *s : order) {
    size_t found = SIZE_MAX;
    for (size_t i = used; i + s->pages <= _pages.size(); ++i) {
      bool contiguous = true;
      for (size_t k = 1; k < s->align_pages; ++k)
        if (_pages[i + k] != _pages[i] + k) { contiguous = false; break; }
      // Every frame in the segment must be a sub-4 GiB bus address.
      bool below4g = true;
      for (size_t k = 0; k < s->pages; ++k)
        if ((_pages[i + k] << 12) > 0xFFFFFFFFull) { below4g = false; break; }
      if (contiguous && below4g) { found = i; break; }
    }
    if (found == SIZE_MAX) {
      error = std::string("no ") + std::to_string(s->align_pages) +
              "-page contiguous run below 4 GiB for " + s->name;
      return false;
    }
    // Physical frame numbers [found, found + pages) back this segment.
    std::vector<uintptr_t> frames;
    for (size_t k = 0; k < s->pages; ++k)
      frames.push_back(_pages[found + k]);
    uint8_t *va = _view + found * kDmaPageBytes;
    if (!MapUserPhysicalPages(va, frames.size(), frames.data())) {
      error = std::string("MapUserPhysicalPages failed for ") + s->name;
      return false;
    }
    s->va = va;
    s->pa = static_cast<uint64_t>(frames[0]) << 12;
    used = found + s->pages;
  }
  return true;
}

} // namespace iwm::dma
