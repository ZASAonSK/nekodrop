// SPDX-License-Identifier: GPL-2.0-only
/* Radio daemon scaffold for Intel 7000-series cards (first target: 3165).
 *
 * It speaks the same winawdl radio pipe as iwxradio, but IwmDevice is a
 * scaffold: without --scaffold, open() refuses to start instead of pretending
 * to drive a card. With --scaffold the pipe, launch grammar and service wiring
 * can be exercised on a build machine with no hardware.
 */
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "awdl_policy.h"
#include "awdl_schedule.h"
#include "iwm_device.h"
#include "iwm_cmd.h"
#include "iwm_dma_pool.h"
#include "iwm_firmware.h"
#include "iwm_fwload.h"
#include "iwm_proxy.h"
#include "iwm_probe.h"
#include "iwm_session.h"
#include "pipe_server.h"
#include "radio_link.h"

namespace {

std::atomic<bool> g_stop{false};
std::atomic<bool> g_device_done{false};

// Same grammar as the other radios ("HH:MM:SS.mmm radio: <text>"): the
// service matches "ready on channel", "bring-up failed: " and friends after
// the "radio: " marker, so "[iwm-radio] ..." lines were never recognised.
void log_line(const std::string &s) {
  SYSTEMTIME t;
  GetLocalTime(&t);
  std::fprintf(stderr, "%02u:%02u:%02u.%03u radio: %s\n", t.wHour, t.wMinute, t.wSecond,
               t.wMilliseconds, s.c_str());
  std::fflush(stderr);
}

BOOL WINAPI on_console(DWORD) {
  g_stop = true;
  return TRUE;
}

struct Options {
  int channel = 6;
  unsigned width = 20;
  std::string country;
  std::string firmware_dir;
  bool scaffold = false;
  bool hw_skeleton = false;
  bool hw_probe = false;
  bool fw_bringup = false;
  bool post_alive = false;
  bool cmd_test = false;
  unsigned run_seconds = 0;
  bool verbose = false;
};

bool parse_options(int argc, char **argv, Options &o) {
  if (argc < 2) return false;
  char *end = nullptr;
  const long channel = std::strtol(argv[1], &end, 10);
  if (end == argv[1] || channel < 1 || channel > 196) return false;
  o.channel = static_cast<int>(channel);
  o.width = o.channel <= 14 ? 20 : 80;
  for (int i = 2; i < argc; i++) {
    const char *a = argv[i];
    if (std::strcmp(a, "--width") == 0 && i + 1 < argc) {
      o.width = static_cast<unsigned>(std::strtoul(argv[++i], nullptr, 10));
      if (o.width != 20 && o.width != 40 && o.width != 80) return false;
    } else if (std::strcmp(a, "--country") == 0 && i + 1 < argc) {
      o.country = argv[++i];
    } else if (std::strcmp(a, "--firmware") == 0 && i + 1 < argc) {
      o.firmware_dir = argv[++i];
    } else if (std::strcmp(a, "--scaffold") == 0) {
      o.scaffold = true;
    } else if (std::strcmp(a, "--hw-skeleton") == 0) {
      o.hw_skeleton = true;
    } else if (std::strcmp(a, "--hw-probe") == 0) {
      o.hw_probe = true;
    } else if (std::strcmp(a, "--fw-bringup") == 0) {
      o.fw_bringup = true;
    } else if (std::strcmp(a, "--post-alive") == 0) {
      o.post_alive = true;
    } else if (std::strcmp(a, "--cmd-test") == 0) {
      o.cmd_test = true;
    } else if (std::strcmp(a, "--run-seconds") == 0 && i + 1 < argc) {
      o.run_seconds = static_cast<unsigned>(std::strtoul(argv[++i], nullptr, 10));
      if (o.run_seconds == 0 || o.run_seconds > 3600) return false;
    } else if (std::strcmp(a, "--verbose") == 0) {
      o.verbose = true;
    } else {
      return false; // never accept a flag the backend does not implement
    }
  }
  return true;
}

// --fw-bringup: one-shot staged firmware bring-up on a real bound card. Loads
// the 7265/3168 firmware, walks apm_init -> firmware upload -> ucode start ->
// alive/ready, logging every stage's CSR state. This is the gate before a real
// monitor-mode port: it proves the card accepts its firmware. It does NOT start
// the radio pipe or transmit frames.
int run_fw_bringup(const std::string &firmware_dir, bool do_post_alive,
                   bool do_cmd_test) {
  log_line("fw-bringup: opening register proxy (driver must be bound to the card)");
  RegProxy proxy;
  std::string error;
  if (!proxy.open(error)) {
    log_line("fw-bringup: regproxy open failed: " + error);
    return 1;
  }
  log_line("fw-bringup: card vendor=" + iwm::probe::hex32(proxy.vendor()) +
           " device=" + iwm::probe::hex32(proxy.device()));
  if (!iwm::regs::supported_device(proxy.device())) {
    log_line("fw-bringup: bound card is not a supported 7000-series");
    return 1;
  }

  // Load and parse the firmware container for this device.
  iwm::FwImage image;
  if (!iwm::load_firmware_for(proxy.device(), firmware_dir, image, error)) {
    log_line("fw-bringup: firmware load failed: " + error);
    return 1;
  }
  log_line("fw-bringup: firmware " + image.human + " api=" +
           std::to_string(image.version.api) + " tlvs=" +
           std::to_string(image.tlv_count()));

  iwm::hw::ProxyHwAccess access(proxy);
  if (!access.open(error) || !access.arm_close_ops(error)) {
    log_line("fw-bringup: HwAccess setup failed: " + error);
    return 1;
  }

  // One locked, mapped AWE scratch buffer reused for every firmware chunk.
  // A real 3165 offers few contiguous sub-4GiB pages (observed 4-14), so:
  //   - lock a big scan batch and grow like the production iwx backend, and
  //   - size the scratch run to the longest contiguous run actually obtained
  //     (upload_section() splits sections into scratch-sized chunks), so even
  //     a 1-2 page run can still load the firmware, just with more chunks.
  const size_t kScanPages = 262144;   // 1 GiB per grow step
  const size_t kMinGrowPages = 16384; // 64 MiB minimum useful grow step
  const int kGrowRounds = 12;
  iwm::dma::AweDmaPool pool;
  // min_pages=1: accept whatever low frames the first allocation returns; grow
  // below adds more and the planner then looks for the longest contiguous run.
  if (!pool.init(kScanPages, 1, error)) {
    log_line("fw-bringup: AWE scratch pool failed: " + error);
    return 1;
  }
  auto report_dma = [&](const char *what) {
    log_line(std::string("fw-bringup: DMA ") + what + ": " +
             std::to_string(pool.pages_locked()) + " pages, longest run " +
             std::to_string(pool.longest_run()));
  };
  report_dma("locked");
  // Grow until we have a reasonably long contiguous run (8 pages is plenty:
  // 32 KiB chunks). Leave Windows at least 1 GiB / 25% of free RAM.
  for (int round = 0; round < kGrowRounds && pool.longest_run() < 8; ++round) {
    const uint64_t locked = uint64_t(pool.pages_locked()) * iwm::dma::kDmaPageBytes;
    const uint64_t avail = iwm::dma::AweDmaPool::available_bytes();
    const uint64_t reserve = std::max<uint64_t>(1024ULL << 20, (locked + avail) / 4);
    const uint64_t headroom = avail > reserve ? avail - reserve : 0;
    const size_t step = static_cast<size_t>(
        std::min<uint64_t>(kScanPages, headroom / iwm::dma::kDmaPageBytes));
    if (step < kMinGrowPages) {
      log_line("fw-bringup: DMA grow: not locking more; Windows has " +
               std::to_string(avail >> 20) + " MiB free");
      break;
    }
    if (!pool.grow(step, error)) { log_line("fw-bringup: DMA grow: " + error); break; }
    report_dma("grew");
  }
  // Scratch = longest contiguous run, capped at 8 pages (32 KiB). With only a
  // 1-page run it is 4 KiB -> 8192 chunks for a 32 MiB image; still bounded.
  const size_t scratch_pages = std::max<size_t>(1, std::min<size_t>(8, pool.longest_run()));
  log_line("fw-bringup: scratch run = " + std::to_string(scratch_pages) + " page(s)");

  // The uCode posts its ALIVE response as an RX packet, not into a fixed SRAM
  // window. Map a minimal RX ring alongside the firmware scratch so the packet
  // has a buffer to land in: rx-status (rb_status), rx-rbd (256 descriptors),
  // rx-buffers (256 x 4 KiB RBs, matching arm_rx's WPTR and RCSR encoding).
  iwm::dma::RingLayout layout;
  const size_t kRxRb = iwm::dma::kRxRingEntries; // 256
  layout.segments.push_back({"fw-scratch", scratch_pages * iwm::dma::kDmaPageBytes,
                             scratch_pages, scratch_pages});
  layout.segments.push_back({"rx-rbd", kRxRb * iwm::dma::kRxRbdBytes,
                             iwm::dma::detail::pages_for(kRxRb * iwm::dma::kRxRbdBytes), 1});
  layout.segments.push_back({"rx-status", iwm::dma::kDmaPageBytes, 1, 1});
  layout.segments.push_back({"rx-buffers", kRxRb * iwm::dma::kRxBufferBytes,
                             kRxRb, 1});
  // 1 KiB-aligned host-DMA buffer for the SCD ring base (post_alive) AND the
  // byte-count table (iwm_update_sched). Needs room for command queue 9's
  // bc table at offset 9*640; 8 pages is ample and keeps 1 KiB alignment.
  const size_t sched_pages = iwm::dma::detail::pages_for(iwm::cmd::kBcTableBytes);
  // SCD_DRAM_BASE_ADDR is a hardware base register: the byte-count table is
  // indexed as base+offset by the SCD, so all pages must be physically adjacent.
  layout.segments.push_back({"sched", sched_pages * iwm::dma::kDmaPageBytes,
                             sched_pages, sched_pages});
  // Host-command channel (--cmd-test): command queue 9 TFD ring
  // (256 x 128 B = 32 KiB, needs a contiguous run) plus one 4 KiB page per
  // command slot (independent pages, no contiguity needed). A 4 KiB page is
  // already 256 B aligned, which is all CBBC_QUEUE(pa>>8) requires.
  if (do_cmd_test) {
    const size_t ring_pages =
        iwm::dma::detail::pages_for(iwm::cmd::kCmdQueueEntries * iwm::dma::kTfdBytes);
    layout.segments.push_back({"cmd-ring",
                               iwm::cmd::kCmdQueueEntries * iwm::dma::kTfdBytes,
                               ring_pages, ring_pages});
    layout.segments.push_back({"cmd-slots",
                               iwm::cmd::kCmdQueueEntries * iwm::dma::kDmaPageBytes,
                               iwm::cmd::kCmdQueueEntries, 1});
  }
  if (!pool.map(layout, error)) {
    log_line("fw-bringup: AWE map failed: " + error);
    return 1;
  }
  log_line("fw-bringup: mapped layout:\n" + layout.describe());
  auto find_seg = [&](const char *name) -> const iwm::dma::DmaSegment * {
    for (const auto &s : layout.segments)
      if (std::strcmp(s.name, name) == 0) return &s;
    return nullptr;
  };
  const iwm::dma::DmaSegment *scratch_seg = find_seg("fw-scratch");
  const iwm::dma::DmaBuf scratch{scratch_seg->va, scratch_seg->pa, scratch_seg->bytes};

  iwm::fwload::RxAliveRing rx_ring;
  rx_ring.status = find_seg("rx-status");
  rx_ring.rbd = find_seg("rx-rbd");
  rx_ring.buffers = find_seg("rx-buffers");
  rx_ring.rb_count = kRxRb;
  log_line("fw-bringup: RX ring ready=" + std::string(rx_ring.ready() ? "yes" : "no"));

  const iwm::dma::DmaSegment *cmd_ring_seg = find_seg("cmd-ring");
  uint64_t cmd_ring_pa = 0;
  if (cmd_ring_seg && cmd_ring_seg->mapped()) cmd_ring_pa = cmd_ring_seg->pa;

  iwm::fwload::Result r =
      iwm::fwload::bring_up(access, image, scratch, &rx_ring, cmd_ring_pa);
  for (const auto &line : r.log.lines) log_line(line);
  log_line("fw-bringup: stage=" + std::to_string(static_cast<int>(r.stage)) +
           " result=" + (r.ok() ? "READY" : "NOT READY"));
  if (!r.ok()) { log_line("fw-bringup: " + r.error); return 1; }

  // post_alive: configure the TX scheduler (SCD) and enable DMA channels so
  // the card is ready for frames, mirroring itlwm iwm_post_alive. ICT is left
  // off deliberately (regproxy polls CSR_INT). Controlled by --post-alive so
  // the bring-up milestone stays independently verifiable.
  if (do_post_alive) {
    const iwm::dma::DmaSegment *sched_seg = find_seg("sched");
    if (!sched_seg || !sched_seg->mapped()) {
      log_line("post-alive: sched DMA buffer not mapped");
      return 1;
    }
    const iwm::dma::DmaBuf sched{sched_seg->va, sched_seg->pa, sched_seg->bytes};
    std::string perr;
    iwm::fwload::BringUpLog plog;
    if (!iwm::fwload::post_alive(access, r.sched_base, sched, plog, perr)) {
      for (const auto &line : plog.lines) log_line(line);
      log_line("post-alive: FAILED: " + perr);
      return 1;
    }
    for (const auto &line : plog.lines) log_line(line);
    log_line("post-alive: OK (SCD + DMA channels configured)");
  } else {
    log_line("post-alive: skipped (pass --post-alive to configure SCD/DMA)");
  }

  // --cmd-test: prove the host-command channel works on the real card by
  // sending TX_ANT_CONFIGURATION (0x98) and waiting for its generic reply.
  // This is the first command in itlwm's init sequence, so a round-trip here
  // unlocks the rest of the init/monitor command path.
  if (do_cmd_test) {
    const iwm::dma::DmaSegment *cmd_slots_seg = find_seg("cmd-slots");
    if (!cmd_ring_seg || !cmd_ring_seg->mapped() ||
        !cmd_slots_seg || !cmd_slots_seg->mapped()) {
      log_line("cmd-test: command DMA regions not mapped");
      return 1;
    }
    const iwm::dma::DmaSegment *sched_seg2 = find_seg("sched");
    const iwm::dma::DmaBuf cmd_ring{cmd_ring_seg->va, cmd_ring_seg->pa,
                                    cmd_ring_seg->bytes};
    const iwm::dma::DmaBuf cmd_slots{cmd_slots_seg->va, cmd_slots_seg->pa,
                                     cmd_slots_seg->bytes};
    const iwm::dma::DmaBuf sched_buf2{sched_seg2->va, sched_seg2->pa,
                                      sched_seg2->bytes};
    iwm::cmd::CommandChannel channel(access, cmd_ring, cmd_slots, sched_buf2,
                                     &cmd_slots_seg->phys_pages);
    channel.program_base();
    log_line("cmd-test: command queue 9 programmed, sending TX_ANT_CONFIGURATION");

    const uint8_t ant_payload[4] = {0x03, 0, 0, 0}; // valid TX antenna bitmask
    std::string cerr;
    // Known-good path: send once with no pre-delay and no CSR_INT ack; send()
    // scans the RX buffers for the reply. Adding retries with new indices or
    // acking CSR_INT here broke a previously working round-trip.
    const uint32_t status =
        channel.send(0x98, 0, ant_payload, sizeof(ant_payload), true,
                     *rx_ring.buffers, rx_ring.rb_count, cerr);
    if (status > 1u) {
      log_line("cmd-test: FAILED: " + cerr);
      char ci[16]; std::snprintf(ci, sizeof(ci), "%08X", access.read32(iwm::regs::CSR_INT));
      log_line(std::string("cmd-test: CSR_INT=0x") + ci);
      if (rx_ring.status)
        log_line("cmd-test: " + iwm::cmd::dump_rx(*rx_ring.buffers, rx_ring.rb_count,
                                                  *rx_ring.status));
      return 1;
    }
    log_line("cmd-test: TX_ANT reply status=0x" +
             [&] { char b[16]; std::snprintf(b, sizeof(b), "%08X", status); return std::string(b); }());

    // Next init/monitor step: PHY_CONTEXT(0x8) to configure the PHY on our
    // AWDL channel. A successful reply proves we can build monitor-setup
    // command payloads, not just the trivial TX_ANT one.
    uint8_t phy[iwm::cmd::kPhyContextBytes] = {};
    iwm::cmd::build_phy_context_cmd(phy, 6); // AWDL channel 6 (2.4 GHz)
    // Wait for the reply so a REPLY_ERROR (INIT ucode rejecting this command)
    // is visible instead of being mistaken for success.
    const uint32_t phy_status =
        channel.send(iwm::cmd::kPhyContextCmd, 0, phy, sizeof(phy), true,
                     *rx_ring.buffers, rx_ring.rb_count, cerr);
    if (phy_status > 1u) {
      log_line("cmd-test: PHY_CONTEXT FAILED: " + cerr);
      return 1;
    }
    log_line("cmd-test: PHY_CONTEXT reply status=" + std::to_string(phy_status));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    // MAC_CONTEXT (0x28): listener MAC, promiscuous filters. Also flags=0.
    uint8_t macctx[iwm::cmd::kMacContextBytes] = {};
    const uint8_t test_addr[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x01};
    iwm::cmd::build_mac_context_cmd(macctx, test_addr);
    const uint32_t mac_status =
        channel.send(iwm::cmd::kMacContextCmd, 0, macctx, sizeof(macctx), true,
                     *rx_ring.buffers, rx_ring.rb_count, cerr);
    if (mac_status > 1u) {
      log_line("cmd-test: MAC_CONTEXT FAILED: " + cerr);
      return 1;
    }
    log_line("cmd-test: MAC_CONTEXT reply status=" + std::to_string(mac_status));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    // BINDING (0x2b): bind PHY(0) + MAC(0). Context commands are fire-and-
    // forget on this firmware (no generic reply), like PHY/MAC context.
    uint8_t binding[iwm::cmd::kBindingCmdBytes] = {};
    iwm::cmd::build_binding_cmd(binding);
    channel.send(0x2b, 0, binding, sizeof(binding), false,
                 *rx_ring.buffers, rx_ring.rb_count, cerr);
    log_line("cmd-test: BINDING sent (fire-and-forget)");
    // Monitor contexts set: let the card listen briefly, then check whether
    // it is delivering frames (beacons / probe requests) into the RX ring.
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    const size_t npkts = iwm::cmd::count_rx_packets(*rx_ring.buffers, rx_ring.rb_count);
    log_line("cmd-test: RX packets after monitor setup = " + std::to_string(npkts));
    log_line("cmd-test: " + iwm::cmd::dump_rx(*rx_ring.buffers, rx_ring.rb_count,
                                               *rx_ring.status));
    log_line("cmd-test: OK (monitor contexts: PHY + MAC + BINDING)");
  }
  return 0;
}

// --hw-probe: one-shot, read-mostly diagnostic against a real card. Opens the
// regproxy client, verifies the PCI id, dumps the calibration registers and
// attempts the CSR alive/ready handshake. It never starts the radio pipe or
// transmits. When the Lock Pages privilege is unavailable the register dump
// still works; only the SRAM-backed alive response is skipped.
int run_hw_probe() {
  log_line("hw-probe: opening register proxy (driver must be bound to the card)");
  RegProxy proxy;
  std::string error;
  if (!proxy.open(error)) {
    log_line("hw-probe: regproxy open failed: " + error);
    return 1;
  }
  log_line("hw-probe: card vendor=" + iwm::probe::hex32(proxy.vendor()) +
           " device=" + iwm::probe::hex32(proxy.device()) +
           " BAR0 bytes=" + std::to_string(proxy.bar_len()));

  if (!iwm::regs::supported_device(proxy.device())) {
    log_line("hw-probe: bound card is not a supported 7000-series (3165/3168/7265)");
    return 1;
  }

  iwm::hw::ProxyHwAccess access(proxy);
  if (!access.open(error)) {
    log_line("hw-probe: HwAccess open failed: " + error);
    return 1;
  }

  // The driver replays these on process exit so DMA is disabled if we die.
  if (!access.arm_close_ops(error)) log_line("hw-probe: warning: " + error);

  log_line("hw-probe: CSR register dump (calibration input):");
  const auto samples = iwm::probe::dump_csr(access);
  log_line(iwm::probe::format_dump(samples));

  // Try to map a host-DRAM window for the alive response. Without it we report
  // the CSR dump only; the card is still safe and untouched beyond reads.
  // Mirror iwxradio's production DMA bring-up: lock a large batch, then grow in
  // bounded rounds until every ring segment fits a contiguous sub-4 GiB run,
  // always leaving Windows at least 1 GiB / 25% of free RAM.
  const size_t kScanPages   = 262144; // 1 GiB per grow step (locked <1 s)
  const size_t kMinGrowPages = 16384;  // 64 MiB minimum useful grow step
  const size_t kLastGrowPages = 1024;  // 4 MiB final partial step
  const int    kGrowRounds   = 12;

  iwm::dma::RingLayout layout = iwm::dma::plan_ring_layout();
  // The 7000 series has a 32-bit bus: only sub-4 GiB frames are usable, and a
  // long-running PC may expose only a few MiB of them (the 3165 machine gave
  // 553 pages). Do NOT copy iwxradio's 8192-page minimum -- that is for a
  // 64-bit card. We only need layout.total_pages() to start, then grow() tries
  // to find longer contiguous runs; a 2-page-fragmented pool falls back below.
  const size_t kMinPages = layout.total_pages();
  iwm::dma::AweDmaPool pool;
  if (!pool.init(kScanPages, kMinPages, error)) {
    log_line("hw-probe: DMA pool unavailable (" + error + ")");
    log_line("hw-probe: skipping SRAM alive handshake; CSR dump above is complete");
    return 0;
  }
  const auto report_dma = [&](const char *what) {
    log_line(std::string("hw-probe: DMA ") + what + ": " +
             std::to_string(pool.pages_locked()) + " pages, longest run " +
             std::to_string(pool.longest_run()) + ", " +
             std::to_string(pool.runs_of(8)) + " runs of 8+ (" +
             (pool.fits(layout, error) ? "enough" : "not enough") + ")");
  };
  report_dma("locked");
  bool took_last = false;
  for (int round = 0; round < kGrowRounds && !pool.fits(layout, error); ++round) {
    const uint64_t locked = uint64_t(pool.pages_locked()) * iwm::dma::kDmaPageBytes;
    const uint64_t avail = iwm::dma::AweDmaPool::available_bytes();
    const uint64_t pre_lock_free = locked + avail;
    const uint64_t reserve_for_os = std::max<uint64_t>(1024ULL << 20, pre_lock_free / 4);
    const uint64_t headroom = avail > reserve_for_os ? avail - reserve_for_os : 0;
    const size_t step = static_cast<size_t>(
        std::min<uint64_t>(kScanPages, headroom / iwm::dma::kDmaPageBytes));
    if (step < kMinGrowPages) {
      if (step >= kLastGrowPages && !took_last) {
        took_last = true;
        if (pool.grow(step, error)) { report_dma("grew (last small step)"); }
        else log_line("hw-probe: DMA grow: " + error);
      } else {
        log_line("hw-probe: DMA: not locking more; Windows has " +
                 std::to_string(avail >> 20) + " MiB free");
      }
      break;
    }
    if (!pool.grow(step, error)) { log_line("hw-probe: DMA grow: " + error); break; }
    report_dma("grew");
  }

  // If the default 8-page TX ring still cannot fit after growing, fall back to
  // a smaller ring sized to the longest run the machine actually supplied.
  if (!pool.fits(layout, error)) {
    const size_t run = pool.longest_run();
    const auto adaptive = iwm::dma::plan_ring_layout_adaptive(run);
    log_line("hw-probe: adaptive TX ring: contiguous run=" +
             std::to_string(run) + " pages -> " +
             std::to_string(adaptive.chosen_tx_entries) + "/" +
             std::to_string(adaptive.requested_tx_entries) + " TFD entries" +
             (adaptive.fell_back ? " (fell back)" : ""));
    layout = adaptive.layout;
    if (!pool.fits(layout, error)) {
      log_line("hw-probe: ring mapping unavailable (" + error + ")");
      log_line("hw-probe: CSR dump above is complete; skipping SRAM handshake");
      return 0;
    }
  }

  if (!pool.map(layout, error)) {
    // Graceful degradation: CSR dump is complete, no hardware was touched
    // beyond reads, and AWE pages are released by the pool destructor.
    log_line("hw-probe: ring mapping unavailable (" + error + ")");
    log_line("hw-probe: skipping SRAM alive handshake; CSR dump above is complete");
    return 0;
  }
  log_line("hw-probe: ring layout:\n" + layout.describe());

  // The first mapped page backs the uCode status block; point the SRAM window
  // at it. Real firmware reports its own offsets through the DRAM table, which
  // will be calibrated from a captured log in the next phase.
  const auto *status_seg = [&]() -> const iwm::dma::DmaSegment * {
    for (const auto &s : layout.segments)
      if (std::strcmp(s.name, "rx-status") == 0) return &s;
    return nullptr;
  }();
  if (status_seg) {
    access.set_sram_window(status_seg->va, iwm::dma::kDmaPageBytes);
    const auto hs = iwm::hw::wait_alive_ready(access, proxy.device());
    for (const auto &step : hs.steps) log_line("  " + step);
    if (!hs.ok()) log_line("hw-probe: alive/ready not reached: " + hs.error);
  }

  // Arm the RX/TX doorbells from the real physical addresses and describe them
  // (do not rely on the pool being the final owner of these pages).
  const auto rx = iwm::dma::arm_rx_from_layout(layout);
  const auto tx = iwm::dma::arm_tx_from_layout(layout);
  log_line("hw-probe: RX arm (" + std::to_string(rx.writes.size()) +
           " writes) / TX arm (" + std::to_string(tx.writes.size()) + " writes) planned");
  return 0;
}

} // namespace

int main(int argc, char **argv) {
  Options opt;
  if (!parse_options(argc, argv, opt)) {
    std::fprintf(stderr,
                 "usage: %s <channel> [--width 20|40|80] [--country XX] "
                 "[--firmware DIR] [--scaffold] [--hw-skeleton] [--hw-probe] [--fw-bringup] [--verbose]\n"
                 "  --scaffold runs the pipe without hardware (tests only)\n"
                 "  --hw-skeleton runs the CSR alive/ready + DMA plan on a memory mirror\n"
                 "  --hw-probe  one-shot read-only diagnostic on a real bound card\n"
                 "  --fw-bringup staged firmware upload + alive on a real bound card (needs --firmware)\n"
                 "  --post-alive with --fw-bringup: configure SCD scheduler + DMA channels after READY\n"
                 "  --cmd-test  with --fw-bringup: send TX_ANT host command, verify reply round-trip\n"
                 "  --run-seconds N  stop the pipe daemon automatically after N seconds (diagnostics)\n",
                 argv[0]);
    return 2;
  }
  const int exclusive = (opt.hw_probe ? 1 : 0) + (opt.fw_bringup ? 1 : 0) +
                        (opt.scaffold ? 1 : 0) + (opt.hw_skeleton ? 1 : 0);
  if (exclusive > 1) {
    std::fprintf(stderr, "--hw-probe/--fw-bringup/--scaffold/--hw-skeleton are mutually exclusive\n");
    return 2;
  }
  if (opt.fw_bringup) {
    if (opt.firmware_dir.empty()) {
      std::fprintf(stderr, "--fw-bringup requires --firmware DIR\n");
      return 2;
    }
    return run_fw_bringup(opt.firmware_dir, opt.post_alive, opt.cmd_test);
  }
  if (opt.hw_probe) return run_hw_probe();
  SetConsoleCtrlHandler(on_console, TRUE);
  if (opt.run_seconds) {
    // Diagnostics use this instead of stdin "quit": the named-pipe wait is not
    // interruptible, so a timer is the only reliable way to end a headless run.
    std::thread([](unsigned seconds) {
      std::this_thread::sleep_for(std::chrono::seconds(seconds));
      g_stop = true;
    }, opt.run_seconds).detach();
  }

  const auto stopping = [] { return g_stop.load(); };
  PipeServer pipe(RADIO_LINK_PIPE_NAME, stopping);
  if (!pipe.valid()) {
    log_line("cannot create " + std::string(RADIO_LINK_PIPE_NAME) + ": is another radio running?");
    return 1;
  }

  IwmDevice dev([](const std::string &line) { log_line(line); },
                opt.scaffold, opt.hw_skeleton);
  std::atomic<bool> ready{false}, failed{false};
  const uint8_t address[6] = {0x00, 0x16, 0xea, 0x31, 0x65, 0x01};

  // Real-hardware session (non-scaffold): owns the DMA pool + live card. RX
  // frames are copied from the session (its pointers are only valid until the
  // next poll) into this queue, fully radiotap-framed, then drained by the
  // main loop into pipe.queue_rx(). Scaffold builds leave it null.
  std::unique_ptr<iwm::IwmRadioSession> session;
  std::mutex addr_mutex;
  uint8_t pending_addr[6] = {};
  bool addr_pending = false;
  std::mutex rxq_mutex;
  std::deque<std::vector<uint8_t>> rx_queue;
  uint8_t peer_seq[16] = {};
  unsigned peer5g = 0;
  std::string peer_cc, peer_cc_said;
  unsigned peer_cc_seen = 0;
  // The peer's AWDL schedule (iwx radio_main's agg.sched, upstream iface161):
  // unicast data to it is held while its sequence has it off our channel.
  // The AC 3168 ucode never sees ACKs for injected frames (Linux bugzilla
  // 196715), so sending into its away slots just loses the frames.
  awdl_sched::PeerSchedule sched{};
  sched.assumeZero = true;
  uint8_t sched_peer[6] = {};
  bool have_sched_peer = false;
  uint64_t sched_peer_rx_us = 0;
  std::atomic<bool> gate_on{true};
  const auto mono_us = [] {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
  };
  auto enqueue_rx = [&](const iwm::MonFrame &f) {
    if (f.len == 0 || f.len > RADIO_LINK_MAX_PAYLOAD) return;
    if (f.len >= 16 && !(f.data[10] & 1)) {
      const uint64_t t = mono_us();
      const uint8_t *from = f.data + 10;
      bool is_sched = have_sched_peer && std::memcmp(from, sched_peer, 6) == 0;
      if (awdl::is_awdl_action(f.data, f.len)) {
        awdl_sched::PeerSyncInfo info{};
        bool bad = false;
        if ((is_sched || !sched.fresh(t)) && awdl_sched::peerSyncFromAction(f.data, f.len, &info, &bad)) {
          if (!is_sched) {
            sched.reset();
            std::memcpy(sched_peer, from, 6);
            have_sched_peer = true;
          }
          sched.notePeerFrame(t);
          sched.note(info, t, static_cast<uint8_t>(opt.channel));
        } else if (is_sched) {
          if (bad) sched.invalidate();
          else sched.notePeerFrame(t);
        }
      } else if (is_sched) {
        sched_peer_rx_us = t;
        sched.notePeerFrame(t);
      }
    }
    // Diagnostics: Block Ack traffic (ADDBA/DELBA actions, BAR, BA) and the
    // first QoS data frames from a peer, with their QoS control.
    {
      static unsigned ba_logged = 0, qos_logged = 0;
      const uint8_t fc0 = f.data[0];
      const bool ba_action = fc0 == 0xD0 && f.len >= 26 && f.data[24] == 3;
      if ((ba_action || fc0 == 0x84 || fc0 == 0x94) && ba_logged < 12) {
        ++ba_logged;
        char h[200];
        int n = std::snprintf(h, sizeof(h), "diag: rx %s len=%zu:",
                              ba_action ? "BA action" : fc0 == 0x84 ? "BAR" : "BA", f.len);
        for (size_t i = 0; i < f.len && i < 40 && n < 190; ++i) n += std::snprintf(h + n, sizeof(h) - n, " %02X", f.data[i]);
        log_line(h);
      }
      if (fc0 == 0x88 && f.len >= 26 && !(f.data[4] & 1) && qos_logged < 4) {
        ++qos_logged;
        char h[96];
        std::snprintf(h, sizeof(h), "diag: rx QoS data len=%zu qos=%02X%02X fc=%02X%02X", f.len, f.data[25],
                      f.data[24], f.data[0], f.data[1]);
        log_line(h);
      }
    }
    // Like the other radios: follow the phone's 5 GHz AWDL channel. The
    // service relaunches the radio there when the link is idle.
    if (awdl::is_awdl_action(f.data, f.len)) {
      uint8_t seq[16];
      if (awdl::peer_sequence(f.data, f.len, seq) && std::memcmp(seq, peer_seq, 16) != 0) {
        std::memcpy(peer_seq, seq, 16);
        const unsigned ch = awdl::peer_channel(seq);
        if (ch && ch != peer5g) {
          peer5g = ch;
          log_line("event: peer-channel " + std::to_string(ch));
        }
      }
      // The phone's country (TLV 12): after 3 matching frames tell the
      // service, which passes it back as --country for MCC_UPDATE.
      char cc[3];
      if (awdl::peer_country(f.data, f.len, cc)) {
        const std::string c(cc, 2);
        peer_cc_seen = (c == peer_cc) ? peer_cc_seen + 1 : 1;
        peer_cc = c;
        if (peer_cc_seen >= 3 && c != peer_cc_said) {
          peer_cc_said = c;
          log_line("event: peer-country " + c);
        }
      }
    }
    constexpr size_t kRt = 10;
    uint8_t rt[kRt] = {0, 0, kRt, 0};
    const uint32_t present = (1u << 1) | (1u << 5); // flags + signal
    std::memcpy(rt + 4, &present, 4);
    rt[9] = static_cast<uint8_t>(f.dbm);
    std::vector<uint8_t> frame;
    frame.reserve(kRt + f.len);
    frame.insert(frame.end(), rt, rt + kRt);
    frame.insert(frame.end(), f.data, f.data + f.len);
    std::lock_guard<std::mutex> lock(rxq_mutex);
    rx_queue.push_back(std::move(frame));
  };

  std::thread stdin_thread([&] {
    char line[128];
    while (!stopping() && std::fgets(line, sizeof(line), stdin)) {
      if (std::strncmp(line, "quit", 4) == 0) {
        g_stop = true;
        // The main thread may sit in a blocking pipe read and never see
        // g_stop. Give the device thread time to stop the card (it polls
        // g_stop), then leave without waiting for the pipe.
        for (int i = 0; i < 400 && !g_device_done; ++i)
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
        log_line("stopped");
        std::fflush(stderr);
        std::_Exit(0);
      }
    }
  });

  // Drain captured frames to the pipe independently of the command loop (the
  // latter blocks in read_exact). queue_rx/flush_send are mutex-protected.
  std::thread rx_flush_thread([&] {
    while (!stopping()) {
      std::vector<std::vector<uint8_t>> batch;
      {
        std::lock_guard<std::mutex> lock(rxq_mutex);
        while (!rx_queue.empty()) {
          batch.push_back(std::move(rx_queue.front()));
          rx_queue.pop_front();
        }
      }
      if (!batch.empty() && pipe.connected()) {
        bool any = false;
        for (const auto &frame : batch) {
          // frame = [radiotap:10][802.11...]; split for queue_rx.
          if (frame.size() > 10)
            any |= pipe.queue_rx({frame.data(), 10}, {frame.data() + 10, frame.size() - 10});
        }
        if (any) pipe.flush_send();
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(3));
    }
  });

  std::thread device_thread([&] {
    if (!opt.scaffold) {
      // Real hardware: run the verified bring-up + monitor path and drive RX.
      if (opt.firmware_dir.empty()) {
        log_line("bring-up failed: real mode requires --firmware DIR");
        failed = true; g_stop = true; return;
      }
      auto s = std::unique_ptr<iwm::IwmRadioSession>(
          new iwm::IwmRadioSession([](const std::string &line) { log_line(line); }));
      s->set_country(opt.country);
      std::string error;
      if (!s->open(opt.firmware_dir, static_cast<uint8_t>(opt.channel), opt.width,
                   address, error)) {
        log_line("bring-up failed: " + error);
        failed = true; g_stop = true; return;
      }
      session = std::move(s);
      ready = true;
      log_line("real hardware: monitor active on channel " + std::to_string(opt.channel));
      log_line("ready on channel " + std::to_string(opt.channel) + ", waiting for a client");
      uint64_t total_rx = 0, total_tx = 0;
      auto last_stat = std::chrono::steady_clock::now();
      std::vector<uint8_t> shm_tx;
      while (!stopping()) {
        {
          uint8_t a[6];
          bool have = false;
          {
            std::lock_guard<std::mutex> l(addr_mutex);
            if (addr_pending) { std::memcpy(a, pending_addr, 6); addr_pending = false; have = true; }
          }
          if (have && !session->set_address(a)) log_line("could not set the AWDL address");
        }
        // awdld sends TX through the shared-memory ring once HELLO advertised
        // it (shm_cap_flag), not as RADIO_LINK_TX pipe messages: drain it
        // here, on the thread that owns the session.
        // Leave frames in awdld's ring while ours is backed up.
        for (int k = 0; k < 64 && session->tx_queued() < 256 && pipe.pop_shm_tx(shm_tx); ++k) {
          size_t at = 0;
          if (shm_tx.size() >= 4) {
            const uint16_t rt = static_cast<uint16_t>(shm_tx[2] | (shm_tx[3] << 8));
            if (rt <= shm_tx.size()) at = rt;
          }
          if (at < shm_tx.size()) session->queue_tx(shm_tx.data() + at, shm_tx.size() - at);
        }
        const auto may_send = [&](const uint8_t *ra) {
          if (!gate_on || !have_sched_peer || std::memcmp(ra, sched_peer, 6) != 0) return true;
          const uint64_t t = mono_us();
          const bool dozing = sched.presentEntries() <= awdl_sched::kPeerDozeMaxEntries &&
                              (!sched_peer_rx_us || t - sched_peer_rx_us > 100000);
          return sched.sendGate(t, dozing, 4000) == awdl_sched::PeerSchedule::SendGate::Open;
        };
        if (unsigned sent = session->pump_tx(may_send)) {
          const uint64_t before = total_tx;
          total_tx += sent;
          if (before < 3 || total_tx / 500 != before / 500)
            log_line("tx: injected " + std::to_string(total_tx) + " frame(s)");
        }
        int n = session->poll(enqueue_rx);
        if (n) {
          total_rx += n;
          if (total_rx <= 5 || total_rx % 100 == 0)
            log_line("rx: delivered " + std::to_string(total_rx) + " frame(s)");
        }
        auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::seconds>(now - last_stat).count() >= 2) {
          log_line(session->rx_stats());
          {
            const uint64_t t = mono_us();
            char sb[160];
            std::snprintf(sb, sizeof(sb),
                          "sched: peer=%d fresh=%d known=%d calibrated=%d present=%u/16 eaw=%lluus gate=%d held=%u",
                          have_sched_peer ? 1 : 0, sched.fresh(t) ? 1 : 0, sched.known() ? 1 : 0,
                          sched.calibrated ? 1 : 0, sched.presentEntries(),
                          static_cast<unsigned long long>(sched.eawUS), gate_on ? 1 : 0, session->tx_held());
            log_line(sb);
          }
          session->check_fw_error();
          // Test knob: C:/ProgramData/nekodrop/iwm-rate.txt = "<rate> <sends> [ack]",
          // rate 6|9|12|18|24|36|48|54 (OFDM Mb/s) or mcs0..mcs7 (HT20).
          static std::string rate_said;
          if (FILE *rf = std::fopen("C:/ProgramData/nekodrop/iwm-rate.txt", "r")) {
            char rb[32] = {}, sb[16] = {}, ab[8] = {}, qb[8] = {}, pb[8] = {}, gb[8] = {};
            const int got = std::fscanf(rf, "%31s %15s %7s %7s %7s %7s", rb, sb, ab, qb, pb, gb);
            const bool peer = got >= 5 && pb[0] == '1';
            const bool gate = got < 6 || gb[0] != '0';
            const bool ack = got < 3 || ab[0] != '0';
            const bool qn = got >= 4 && qb[0] == '1';
            std::fclose(rf);
            const std::string r = got >= 1 ? rb : "auto";
            const unsigned sends = got >= 2 ? static_cast<unsigned>(std::atoi(sb)) : 120u;
            static const struct { const char *n; uint32_t v; } kOfdm[] = {
                {"6", 0}, {"9", 15}, {"12", 5}, {"18", 7}, {"24", 9}, {"36", 11}, {"48", 1}, {"54", 3}};
            uint32_t v = 0;
            bool known = false;
            for (const auto &o : kOfdm) if (r == o.n) { v = o.v; known = true; }
            if (r == "auto") { v = iwm::IwmRadioSession::kRateLadder; known = true; }
            if (!known && r.size() == 4 && r.compare(0, 3, "mcs") == 0 && r[3] >= '0' && r[3] <= '7') {
              v = (1u << 8) | static_cast<uint32_t>(r[3] - '0');
              known = true;
            }
            const std::string said = r + " " + std::to_string(sends) + (ack ? " ack" : " noack") + (qn ? " qn" : "") + (peer ? " peer" : "") + (gate ? " gate" : "");
            if (known && said != rate_said) {
              rate_said = said;
              session->set_data_rate(v, sends, ack, qn, peer);
              gate_on = gate;
              log_line("tx: unicast data rate " + r + ", " + std::to_string(sends) + " send(s)" +
                       (ack ? "" : ", no ACK") + (qn ? ", QoS normal ACK" : "") +
                       (peer ? ", peer station" : "") + (gate ? ", schedule gate" : ""));
            }
          }
          last_stat = now;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      session->stop();
      g_device_done = true;
      return;
    }

    // Scaffold: no hardware, keep the pipe/launch grammar testable.
    RadioOpenOptions open_opts;
    open_opts.firmware_dir = opt.firmware_dir;
    open_opts.country = opt.country;
    std::string error;
    if (!dev.open(open_opts, error)) {
      log_line("bring-up failed: " + error);
      failed = true;
      g_stop = true;
      return;
    }
    if (!dev.start_monitor(static_cast<uint8_t>(opt.channel), opt.width, address)) {
      log_line("iwm scaffold: start_monitor failed");
      failed = true;
      g_stop = true;
      return;
    }
    ready = true;
    while (!stopping()) {
      dev.poll();
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    dev.stop();
  });

  while (!ready && !failed && !stopping()) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  if (failed) {
    g_stop = true;
    device_thread.join();
    rx_flush_thread.join();
    stdin_thread.detach();
    return 1;
  }

  std::vector<uint8_t> payload;
  while (!stopping() && pipe.wait_for_client()) {
    radio_link_hello hello{RADIO_LINK_VERSION, static_cast<uint8_t>(opt.channel),
                           static_cast<uint8_t>(opt.channel <= 14 ? 20 : opt.width), {pipe.shm_cap_flag(), 0}};
    if (!pipe.send(RADIO_LINK_HELLO, {reinterpret_cast<const uint8_t *>(&hello), sizeof(hello)})) {
      pipe.drop_client();
      continue;
    }
    log_line("client connected");
    radio_link_header header{};
    while (!stopping() && pipe.read_exact(&header, sizeof(header))) {
      if (header.length > RADIO_LINK_MAX_PAYLOAD) {
        log_line("oversized radio frame");
        pipe.drop_client();
        break;
      }
      payload.resize(header.length);
      if (!pipe.read_exact(payload.data(), header.length)) {
        pipe.drop_client();
        break;
      }
      switch (header.type) {
      case RADIO_LINK_TX: {
        // radiotap's own length is at bytes 2..3; the 802.11 frame follows it.
        size_t at = 0;
        if (payload.size() >= 4) {
          const uint16_t rt = static_cast<uint16_t>(payload[2] | (payload[3] << 8));
          if (rt <= payload.size()) at = rt;
        }
        const uint8_t *frame = payload.data() + at;
        const size_t frame_len = payload.size() - at;
        if (session) {
          session->queue_tx(frame, frame_len);
        } else {
          TxRate rate{};
          dev.transmit(frame, frame_len, rate);
        }
        break;
      }
      case RADIO_LINK_SET_CHANNEL:
        if (payload.size() >= 1) dev.set_channel(payload[0], opt.width);
        break;
      case RADIO_LINK_SET_ADDRESS:
        if (payload.size() >= 6) {
          if (session) {
            // The device thread owns the command channel; hand it over.
            std::lock_guard<std::mutex> l(addr_mutex);
            std::memcpy(pending_addr, payload.data(), 6);
            addr_pending = true;
          } else {
            dev.set_address(payload.data());
          }
        }
        break;
      default:
        break;
      }
    }
    pipe.drop_client();
    log_line("client gone");
  }

  g_stop = true;
  device_thread.join();
  rx_flush_thread.join();
  stdin_thread.detach();
  return 0;
}
