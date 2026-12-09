// SPDX-License-Identifier: GPL-2.0-only
/* Persistent hardware session for Intel 7000-series (3165), used by the radio
 * daemon's long-running pipe mode. It owns the entire verified hardware path
 * that run_fw_bringup() exercised as a one-shot diagnostic:
 *   RegProxy -> ProxyHwAccess -> AWE DMA pool -> bring_up -> post_alive
 *   -> host command channel -> monitor setup (PHY/MAC/BINDING).
 *
 * Once open(), the card is in monitor mode with RX ring armed. poll() scans
 * the RX ring for new 802.11 frames and hands them to a callback; inject()
 * writes a raw 802.11 frame to a TX ring (added incrementally).
 *
 * Ownership: the AWE pool backs every DmaSegment's VA/PA, so the pool and the
 * layout MUST outlive all DmaBuf/DmaSegment views handed to submodules. They
 * are members here and declared before the views are used, and nothing moves
 * after map() (AWE view is stable for the process lifetime).
 */
#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "iwm_cmd.h"
#include "iwm_dma.h"
#include "iwm_dma_pool.h"
#include "iwm_firmware.h"
#include "iwm_fwload.h"
#include "iwm_proxy.h"
#include "iwm_regs.h"

namespace iwm {

// Bring the dma:: helpers into this namespace so the session reads cleanly.
using dma::AweDmaPool;
using dma::DmaBuf;
using dma::DmaSegment;
using dma::RingLayout;
using dma::kDmaPageBytes;
using dma::kRxBufferBytes;
using dma::kRxRingEntries;
using dma::kRxRbdBytes;
using dma::kTfdBytes;

// Parsed 802.11 frame delivered from the RX ring. Layout matches RxFrame's
// needs; radio_main converts to the pipe's radiotap framing.
struct MonFrame {
  const uint8_t *data = nullptr; // 802.11 frame, no FCS
  size_t len = 0;
  int8_t dbm = -127;
  uint8_t channel = 0;
  uint32_t rate_n_flags = 0;
  uint16_t status = 0;
};

class IwmRadioSession {
 public:
  using LogFn = void (*)(const std::string &);

  explicit IwmRadioSession(LogFn log) : _log(log) {}
  ~IwmRadioSession() { stop(); }

  IwmRadioSession(const IwmRadioSession &) = delete;
  IwmRadioSession &operator=(const IwmRadioSession &) = delete;

  bool open(const std::string &firmware_dir, uint8_t channel, unsigned width,
            const uint8_t address[6], std::string &error) {
    L("session: opening register proxy");
    if (!_proxy.open(error)) { L("session: regproxy open failed: " + error); return false; }
    if (!regs::supported_device(_proxy.device())) {
      error = "bound card is not a supported 7000-series";
      L("session: " + error); return false;
    }
    char db[32];
    std::snprintf(db, sizeof(db), "%04X", _proxy.device());
    L(std::string("session: card device=0x") + db);

    if (!iwm::load_firmware_for(_proxy.device(), firmware_dir, _image, error)) {
      L("session: firmware load failed: " + error); return false;
    }
    if (!_access.open(error) || !_access.arm_close_ops(error)) {
      L("session: HwAccess setup failed: " + error); return false;
    }

    // Lock a large scan batch and grow until we have contiguous runs for the
    // scratch/TFD-ring/SCD buffers (same policy as the verified one-shot path).
    constexpr size_t kScanPages = 262144;   // 1 GiB per grow step
    constexpr size_t kMinGrowPages = 16384; // 64 MiB minimum useful step
    if (!_pool.init(kScanPages, 1, error)) {
      L("session: AWE pool failed: " + error); return false;
    }
    // Need two physically-contiguous runs: sched(5 pages) and cmd-ring(8)
    // are indexed by hardware base+offset. fw-scratch is now only 1 page
    // (each firmware chunk is <=4095 B and always reuses the base address).
    for (int round = 0; round < 12 && _pool.runs_of(8) < 2; ++round) {
      const uint64_t locked = uint64_t(_pool.pages_locked()) * kDmaPageBytes;
      const uint64_t avail = AweDmaPool::available_bytes();
      const uint64_t reserve = std::max<uint64_t>(1024ULL << 20, (locked + avail) / 4);
      const uint64_t headroom = avail > reserve ? avail - reserve : 0;
      const size_t step = static_cast<size_t>(
          std::min<uint64_t>(kScanPages, headroom / kDmaPageBytes));
      if (step < kMinGrowPages) break;
      if (!_pool.grow(step, error)) { L("session: DMA grow: " + error); break; }
    }
    L("session: DMA " + std::to_string(_pool.pages_locked()) + " pages, longest run " +
      std::to_string(_pool.longest_run()) + ", 8-page runs " + std::to_string(_pool.runs_of(8)));

    build_layout();
    if (!_pool.map(_layout, error)) { L("session: AWE map failed: " + error); return false; }

    _scratch = seg_buf("fw-scratch");
    _rx.status = seg("rx-status");
    _rx.rbd = seg("rx-rbd");
    _rx.buffers = seg("rx-buffers");
    _rx.rb_count = kRxRingEntries;
    const DmaSegment *cmd_ring_seg = seg("cmd-ring");
    uint64_t cmd_ring_pa = cmd_ring_seg && cmd_ring_seg->mapped() ? cmd_ring_seg->pa : 0;

    fwload::Result r = fwload::bring_up(_access, _image, _scratch, &_rx, cmd_ring_pa);
    for (const auto &line : r.log.lines) L(line);
    if (!r.ok()) { error = "bring_up: " + r.error; L("session: " + error); return false; }
    L("session: ALIVE/READY ok");

    DmaBuf sched = seg_buf("sched");
    fwload::BringUpLog plog;
    if (!fwload::post_alive(_access, r.sched_base, sched, plog, error)) {
      for (const auto &line : plog.lines) L(line);
      L("session: post_alive failed: " + error); return false;
    }
    L("session: post_alive ok");

    // Host command channel: verified TX_ANT round-trip + monitor contexts.
    const DmaSegment *cmd_slots = seg("cmd-slots");
    const DmaSegment *sched_seg = seg("sched");
    if (!cmd_ring_seg || !cmd_slots || !sched_seg) {
      error = "command DMA regions not mapped"; return false;
    }
    DmaBuf ring{cmd_ring_seg->va, cmd_ring_seg->pa, cmd_ring_seg->bytes};
    DmaBuf slots{cmd_slots->va, cmd_slots->pa, cmd_slots->bytes};
    DmaBuf sched2{sched_seg->va, sched_seg->pa, sched_seg->bytes};
    _cmd.reset(new cmd::CommandChannel(_access, ring, slots, sched2,
                                       &cmd_slots->phys_pages));
    _cmd->program_base();

    const uint8_t ant[4] = {0x03, 0, 0, 0};
    uint32_t st = _cmd->send(0x98, 0, ant, sizeof(ant), true,
                             *_rx.buffers, _rx.rb_count, error);
    if (st == 0xFFFFFFFFu) { L("session: TX_ANT command failed: " + error); return false; }
    L("session: TX_ANT ok");

    // Monitor contexts (fire-and-forget on this firmware).
    std::vector<uint8_t> phy(cmd::kPhyContextBytes, 0);
    cmd::build_phy_context_cmd(phy.data(), channel);
    _cmd->send(0x08, 0, phy.data(), phy.size(), false, *_rx.buffers, _rx.rb_count, error);
    std::vector<uint8_t> mac(cmd::kMacContextBytes, 0);
    cmd::build_mac_context_cmd(mac.data(), address ? address : kDefaultAddr);
    _cmd->send(0x28, 0, mac.data(), mac.size(), false, *_rx.buffers, _rx.rb_count, error);
    std::vector<uint8_t> bind(cmd::kBindingCmdBytes, 0);
    cmd::build_binding_cmd(bind.data());
    _cmd->send(0x2b, 0, bind.data(), bind.size(), false, *_rx.buffers, _rx.rb_count, error);

    // ADD_STA (0x18) monitor/listener station: without this the uCode does not
    // deliver 802.11 frames to the RX ring (only ALIVE/notifications arrive).
    std::vector<uint8_t> sta(cmd::kAddStaCmdBytes, 0);
    cmd::build_add_sta_cmd(sta.data());
    _cmd->send(0x18, 0, sta.data(), sta.size(), false, *_rx.buffers, _rx.rb_count, error);
    L("session: ADD_STA monitor station sent");
    L("session: monitor contexts set on channel " + std::to_string(channel));

    _channel = channel;
    _open = true;
    // Snapshot the current RB contents so poll() only reports NEW frames.
    capture_rx_baseline();
    return true;
  }

  // Scan the RX ring for frames that arrived since the last poll. Returns the
  // number delivered. `cb` receives a pointer valid only until the next poll.
  template <class Fn>
  int poll(Fn cb) {
    if (!_open || !_rx.status) return 0;
    int delivered = 0;

    // itlwm iwm_notif_intr / non-MQ path: advance from our read cursor to the
    // uCode's closed_rb_num, process each RB, then publish the new WPTR. If we
    // never write WPTR the uCode runs out of buffers and stops posting frames.
    const uint16_t closed = rd16le(_rx.status->va) & 0x0FFF;
    const size_t hw = closed & (_rx.rb_count - 1);
    size_t guard = 0;
    while (_rb_cur != hw && guard++ < _rx.rb_count) {
      const size_t b = _rb_cur;
      const uint8_t *rb = _rx.buffers->va + b * kDmaPageBytes;
      // Each packet: [len_n_flags:4][rx hdr:4][MPDU desc:48][802.11 frame].
      size_t off = 0;
      while (off + 8 <= kDmaPageBytes) {
        const uint32_t lnf = rd32le(rb + off);
        const uint32_t flen = lnf & 0x3FFF;
        if (lnf == 0 || lnf == 0xFFFFFFFFu || flen < 8 ||
            off + 4 + flen > kDmaPageBytes) break;
        const uint8_t code = rb[off + 4];
        if (code == REPLY_RX_MPDU_CMD && flen > 8 + kMpduDescBytes) {
          const uint8_t *desc = rb + off + 8;
          const uint16_t mpdu_len = rd16le(desc);
          const uint16_t dstatus = rd16le(desc + 18); // status field in desc
          constexpr uint16_t kCrcOk = 0x01, kOverrunOk = 0x02;
          if (mpdu_len && (dstatus & (kCrcOk | kOverrunOk)) == (kCrcOk | kOverrunOk) &&
              off + 8 + kMpduDescBytes + mpdu_len <= kDmaPageBytes) {
            MonFrame f;
            f.data = desc + kMpduDescBytes;
            f.len = mpdu_len;
            f.channel = _channel;
            f.status = dstatus;
            // v1 begins at desc+20: rate_n_flags @ +8, energy_a @ +12.
            f.rate_n_flags = rd32le(desc + 28);
            f.dbm = static_cast<int8_t>(-100 + (desc[32] & 0x7F));
            cb(f);
            ++delivered;
          }
        }
        off += 4 + ((flen + 3) & ~size_t(3));
      }
      // Recycle this RB (mirror iwm_rx_addbuf: clear it so the uCode may reuse).
      std::memset(const_cast<uint8_t *>(rb), 0, kDmaPageBytes);
      _rb_cur = (_rb_cur + 1) & (_rx.rb_count - 1);
    }
    if (guard > 0) {
      // Publish processed RBs. itlwm aligns WPTR down to a multiple of 8.
      const uint16_t wptr = ((hw == 0) ? (_rx.rb_count - 1) : (hw - 1)) & ~size_t(7);
      _access.write32(regs::FH_RSCSR_CHNL0_RBDCB_WPTR_REG, wptr);
    }
    return delivered;
  }

  uint8_t channel() const { return _channel; }
  bool open() const { return _open; }

  // Diagnostic summary of the RX ring: status word + per-code packet counts.
  std::string rx_stats() const {
    if (!_rx.status || !_rx.buffers) return "rx: no ring";
    const uint8_t *st = _rx.status->va;
    char b[96];
    std::snprintf(b, sizeof(b), "closed=%u finished=%u",
                  rd16le(st), rd16le(st + 4));
    std::string s = std::string("rx-status ") + b;
    unsigned counts[256] = {};
    unsigned nonempty = 0;
    for (size_t rb = 0; rb < _rx.rb_count; ++rb) {
      const uint8_t *p = _rx.buffers->va + rb * kDmaPageBytes;
      size_t off = 0;
      while (off + 8 <= kDmaPageBytes) {
        const uint32_t lnf = rd32le(p + off);
        const uint32_t flen = lnf & 0x3FFF;
        if (lnf == 0 || lnf == 0xFFFFFFFFu || flen < 8 ||
            off + 4 + flen > kDmaPageBytes) break;
        counts[p[off + 4]]++;
        ++nonempty;
        off += 4 + ((flen + 3) & ~size_t(3));
      }
    }
    s += " nonempty=" + std::to_string(nonempty);
    for (unsigned c = 0; c < 256; ++c)
      if (counts[c]) {
        char x[32]; std::snprintf(x, sizeof(x), " code[%02X]=%u", c, counts[c]);
        s += x;
      }
    // Dump raw bytes of the first few packets so an unexpected code can be
    // identified (notification vs mis-parsed 802.11 data frame).
    for (size_t rb = 0; rb < _rx.rb_count && rb < 8; ++rb) {
      const uint8_t *p = _rx.buffers->va + rb * kDmaPageBytes;
      const uint32_t lnf = rd32le(p);
      const uint32_t flen = lnf & 0x3FFF;
      if (lnf == 0 || lnf == 0xFFFFFFFFu || flen < 8 || flen > 128) continue;
      char x[16]; std::snprintf(x, sizeof(x), " | RB%u(", unsigned(rb)); s += x;
      for (size_t k = 0; k < std::min<size_t>(48, flen); ++k) {
        std::snprintf(x, sizeof(x), "%02X", p[k]); s += x;
      }
      s += ")";
    }
    return s;
  }

  void stop() {
    if (!_open) return;
    _open = false;
    _cmd.reset();
    // ProxyHwAccess::arm_close_ops registered a process-exit hook that tears
    // down the DMA close operations; no explicit close API exists here.
  }

 private:
  static constexpr size_t kBcTableBytes = 31 * 640;
  static constexpr uint8_t REPLY_RX_MPDU_CMD = 0xC1;
  static constexpr size_t kMpduDescBytes = 48; // iwm_rx_mpdu_desc incl. v1
  static const uint8_t kDefaultAddr[6];

  void L(const std::string &s) const { if (_log) _log("session: " + s); }

  void build_layout() {
    _layout.segments.clear();
    const size_t kRxRb = kRxRingEntries;
    // Firmware chunks are <=4095 B and always DMA'd from the scratch base, so
    // a single page suffices; no contiguity requirement. Only sched (SCD
    // base+offset) and cmd-ring (TFD indexed by base+idx) need contiguous runs.
    _layout.segments.push_back({"fw-scratch", kDmaPageBytes, 1, 1});
    _layout.segments.push_back({"rx-rbd", kRxRb * kRxRbdBytes,
                                dma::detail::pages_for(kRxRb * kRxRbdBytes), 1});
    _layout.segments.push_back({"rx-status", kDmaPageBytes, 1, 1});
    _layout.segments.push_back({"rx-buffers", kRxRb * kRxBufferBytes, kRxRb, 1});
    const size_t sched_pages = dma::detail::pages_for(kBcTableBytes);
    _layout.segments.push_back({"sched", sched_pages * kDmaPageBytes,
                                sched_pages, sched_pages});
    const size_t ring_pages = dma::detail::pages_for(cmd::kCmdQueueEntries * kTfdBytes);
    _layout.segments.push_back({"cmd-ring", cmd::kCmdQueueEntries * kTfdBytes,
                                ring_pages, ring_pages});
    _layout.segments.push_back({"cmd-slots", cmd::kCmdQueueEntries * kDmaPageBytes,
                                cmd::kCmdQueueEntries, 1});
  }

  const DmaSegment *seg(const char *name) const {
    for (const auto &s : _layout.segments)
      if (std::strcmp(s.name, name) == 0) return &s;
    return nullptr;
  }
  DmaBuf seg_buf(const char *name) const {
    const DmaSegment *s = seg(name);
    return s ? DmaBuf{s->va, s->pa, s->bytes} : DmaBuf{};
  }
  void capture_rx_baseline() {
    // Start the read cursor at the uCode's current closed_rb_num so we only
    // process frames posted after monitor setup (ALIVE + its notifications
    // already occupy the earlier RBs).
    if (_rx.status)
      _rb_cur = (rd16le(_rx.status->va) & 0x0FFF) & (_rx.rb_count - 1);
  }

  static uint32_t rd32le(const uint8_t *p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
  }
  static uint16_t rd16le(const uint8_t *p) {
    return uint16_t(p[0] | (uint16_t(p[1]) << 8));
  }

  LogFn _log;
  RegProxy _proxy;
  hw::ProxyHwAccess _access{_proxy};
  FwImage _image;
  AweDmaPool _pool;
  RingLayout _layout;
  DmaBuf _scratch;
  fwload::RxAliveRing _rx;
  std::unique_ptr<cmd::CommandChannel> _cmd;
  std::unordered_set<uint64_t> _seen;
  size_t _rb_cur = 0; // next RX buffer to process (uCode write cursor chase)
  uint8_t _channel = 0;
  bool _open = false;
};

inline const uint8_t IwmRadioSession::kDefaultAddr[6] = {0x02, 0, 0, 0, 0, 1};

} // namespace iwm
