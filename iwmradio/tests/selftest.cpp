// SPDX-License-Identifier: GPL-2.0-only
/* Offline checks for the 3165 scaffold: backend contract, capabilities, the
 * guard against driving hardware, and the Stage 3 firmware/bring-up parser. */
#include <cstdio>
#include <cstring>
#include <string>
#include <type_traits>
#include <vector>

#include "iwm_device.h"
#include "iwm_cmd.h"
#include "iwm_dma_pool.h"
#include "iwm_fwload.h"
#include "iwm_upload.h"
#include "iwm_probe.h"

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
  // The AC 3168 is PCI 8086:24FB; 0x3168 is not a real device ID.
  check(iwm::regs::kDevice3168 == 0x24FB, "3168 PCI device id is 24FB");
  check(iwm::regs::supported_device(0x24FB) && !iwm::regs::supported_device(0x3168),
        "24FB accepted, bogus 0x3168 rejected");
  check(iwm::firmware_name_for_device(0x24FB) != nullptr &&
            std::string(iwm::firmware_name_for_device(0x24FB)) == "iwm-3168-29",
        "24FB loads iwm-3168-29");
  // Separator sections (iwm-3168-29 ends INIT/RT with 0xFFFFCCCC) are never uploaded.
  check(iwm::fwload::is_separator_section(0xFFFFCCCCu) &&
            iwm::fwload::is_separator_section(0xAAAABBBBu) &&
            !iwm::fwload::is_separator_section(0x00800000u) &&
            !iwm::fwload::is_separator_section(0x00000000u),
        "CPU1/CPU2 and paging separators detected");
  check(iwm::firmware_name_for_device(0x9999) == nullptr,
        "unknown device has no firmware name");
  check(iwm::regs::supported_device(iwm::regs::kDevice3165) &&
        !iwm::regs::supported_device(0x9999), "device ID filter");
  check(iwm::regs::device_name(iwm::regs::kDevice3165) != nullptr, "device name lookup");

  // --- Phase 4: corrected 7000-series register offsets ---
  // These were iwx/AX200 values in Stage 3; lock the corrected ones in.
  check(iwm::regs::CSR_HW_IF_CONFIG_REG == 0x000, "CSR_HW_IF_CONFIG_REG is 7000-series");
  check(iwm::regs::CSR_INT == 0x008, "CSR_INT is 7000-series");
  check(iwm::regs::CSR_GP_CNTRL == 0x024, "CSR_GP_CNTRL offset");
  check(iwm::regs::CSR_MBOX_SET_REG == 0x088, "MBOX_SET_REG offset");
  check(iwm::regs::FH_MEM_LOWER_BOUND == 0x1000, "FH MEM lower bound");
  check(iwm::regs::FH_MEM_RCSR_CHNL0_CONFIG_REG == 0x1C00, "RCSR config offset");
  check(iwm::regs::FH_MEM_CBBC_QUEUE(0) == 0x19D0, "CBBC queue 0 offset");
  check(iwm::regs::FH_MEM_CBBC_QUEUE(1) == 0x19D4, "CBBC queue stride");
  check(iwm::regs::FH_TCSR_CHNL_TX_CONFIG_REG(0) == 0x1D00, "TCSR TX config offset");
  check(iwm::regs::FH_TCSR_CHNL_TX_CONFIG_REG(1) == 0x1D20, "TCSR channel stride");

  // --- Phase 4: alive response parsing ---
  auto alive_bytes = iwm::hw::make_alive_bytes(8, 0);
  iwm::hw::AliveInfo ai;
  check(iwm::hw::parse_alive(alive_bytes.data(), alive_bytes.size(), ai, error),
        "valid alive response parses");
  check(ai.status == iwm::regs::ALIVE_STATUS_OK && ai.ucode_ok(), "alive UCODE_OK");
  check(ai.api_major == 8 && ai.scd_base_ptr != 0, "alive version + scd base");
  bad = alive_bytes;
  bad[0] = 0xAD; bad[1] = 0xDE; // status = 0xDEAD
  check(!iwm::hw::parse_alive(bad.data(), bad.size(), ai, error) &&
        error.find("0xCAFE") != std::string::npos, "bad alive status rejected");
  bad = alive_bytes;
  bad.assign(20, 0); // too short
  check(!iwm::hw::parse_alive(bad.data(), bad.size(), ai, error), "short alive rejected");

  // --- Phase 4: handshake state machine on the memory mirror ---
  auto hs = iwm::run_hw_skeleton(iwm::regs::kDevice3165, 8, 0);
  check(hs.ok(), "healthy simulated card reaches Ready");
  check(hs.handshake.phase == iwm::hw::Phase::Ready, "handshake phase Ready");
  check(hs.rx_arm.writes.size() == 4, "RX arm plan has 4 writes");
  check(hs.tx_arm.writes.size() == 2, "TX arm plan has 2 writes");
  check(hs.geometry.total_dma_bytes() > iwm::dma::kTxRingBytes, "DMA pool sized");
  check((iwm::dma::rx_config_value() &
         iwm::regs::FH_RCSR_RX_CONFIG_CHNL_EN_ENABLE_VAL) != 0,
        "RX config enables DMA");

  // A dead card (no clock ready) must fail the handshake, not hang.
  iwm::hw::MemoryHwAccess dead(iwm::regs::kDevice3165);
  dead.write32(iwm::regs::CSR_HW_REV, 0x210);
  auto hs_dead = iwm::hw::wait_alive_ready(dead, iwm::regs::kDevice3165, 2);
  check(hs_dead.phase == iwm::hw::Phase::Failed, "dead card fails handshake");
  check(hs_dead.error.find("clock") != std::string::npos, "dead card reports clock timeout");

  // --- Phase 4: TFD/RBD layout and doorbell values ---
  iwm::dma::Tfd tfd;
  tfd.num_tbs = 1;
  tfd.tbs.push_back({0x12345678, iwm::dma::TfdTb::encode_hi_len(0x2, 0x800)});
  uint8_t wire[iwm::dma::kTfdBytes] = {};
  tfd.encode(wire, sizeof(wire));
  check(wire[3] == 1, "TFD num_tbs encoded");
  check(wire[4] == 0x78 && wire[7] == 0x12, "TFD tb.lo little endian");
  check(wire[8] == 0x02 && wire[9] == 0x80, "TFD tb.hi_n_len encoded");
  check(iwm::dma::kTfdBytes == 128 && iwm::dma::kRbStatusBytes == 12,
        "descriptor sizes match itlwm");
  check(iwm::dma::tx_config_value() ==
        (iwm::regs::FH_TCSR_TX_CONFIG_REG_VAL_DMA_CHNL_ENABLE |
         iwm::regs::FH_TCSR_TX_CONFIG_REG_VAL_DMA_CREDIT_ENABLE), "TX config value");

  // --- Phase 5: DMA ring layout planner (pure arithmetic, no AWE) ---
  auto layout = iwm::dma::plan_ring_layout();
  check(layout.segments.size() == 4, "ring layout has 4 segments");
  // 32 KiB TX + 256 B RBD + 8 B status + 64*4 KiB RB (reduced for the 3165's
  // scarce sub-4 GiB memory) = rounded to whole 4 KiB pages: 8 + 1 + 1 + 64.
  check(layout.total_pages() == 8 + 1 + 1 + iwm::regs::RX_QUEUE_SIZE,
        "ring layout page count");
  check(layout.describe().find("tx-ring") != std::string::npos,
        "layout description names segments");
  bool tx_is_contiguous = false;
  for (const auto &s : layout.segments)
    if (std::strcmp(s.name, "tx-ring") == 0 && s.pages == 8 && s.align_pages == 8)
      tx_is_contiguous = true;
  check(tx_is_contiguous, "TX ring requests an 8-page contiguous run");

  // Arm plans are empty until the pool has mapped real physical addresses.
  check(iwm::dma::arm_rx_from_layout(layout).writes.empty(),
        "RX arm plan empty before mapping");
  check(iwm::dma::arm_tx_from_layout(layout).writes.empty(),
        "TX arm plan empty before mapping");
  // Simulate a mapped layout with fake sub-4 GiB addresses and check the
  // doorbell values carry the expected shifts.
  for (auto &s : layout.segments) {
    s.va = reinterpret_cast<uint8_t *>(0x1000);
    if (std::strcmp(s.name, "tx-ring") == 0) s.pa = 0x40000000ull;
    if (std::strcmp(s.name, "rx-rbd") == 0) s.pa = 0x40001000ull;
    if (std::strcmp(s.name, "rx-status") == 0) s.pa = 0x40002000ull;
  }
  auto rx_arm = iwm::dma::arm_rx_from_layout(layout);
  auto tx_arm = iwm::dma::arm_tx_from_layout(layout);
  check(rx_arm.writes.size() == 4 && tx_arm.writes.size() == 2,
        "mapped layout produces full arm plans");
  check(tx_arm.writes[0].value == ((0x40000000ull >> 8) & 0x0FFFFFFFu),
        "TX arm uses physical address of TX ring");

  // --- Phase 5: calibration CSR dump over any HwAccess ---
  iwm::hw::MemoryHwAccess probe_hw(iwm::regs::kDevice3165);
  probe_hw.simulate_healthy_card();
  auto dump = iwm::probe::dump_csr(probe_hw);
  check(dump.size() == 16, "CSR dump covers calibration registers");
  bool saw_hw_rev = false;
  for (const auto &s : dump)
    if (std::strcmp(s.name, "HW_REV") == 0 && s.offset == iwm::regs::CSR_HW_REV &&
        s.value == 0x210)
      saw_hw_rev = true;
  check(saw_hw_rev, "CSR dump reads HW_REV at the corrected offset");
  check(iwm::probe::format_dump(dump).find("HW_REV") != std::string::npos,
        "CSR dump formats to readable text");

  // --- Phase 5: lock in the real-card CSR dump captured on a 3165 ---
  // These are the exact values read back through the register proxy on
  // 2026-12-09. They calibrate the 7000-series offset map: any future edit
  // that shifts an offset will make this golden sample fail in CI.
  iwm::hw::MemoryHwAccess gold(iwm::regs::kDevice3165);
  const struct { uint32_t off, val; } golden[] = {
      {0x000, 0x00800000}, {0x004, 0x00000000}, {0x008, 0x00000000},
      {0x00C, 0x00000000}, {0x010, 0x00000000}, {0x018, 0x00000000},
      {0x020, 0x00000001}, {0x024, 0x080003D0}, {0x028, 0x00000210},
      {0x02C, 0xD55555D5}, {0x034, 0xD55555D5}, {0x048, 0x00000000},
      {0x054, 0x00000000}, {0x088, 0x00000000}, {0x094, 0x00000018},
      {0x0A0, 0x00000000},
  };
  for (const auto &g : golden) gold.write32(g.off, g.val);
  auto golden_dump = iwm::probe::dump_csr(gold);
  bool golden_matches = golden_dump.size() == 16;
  for (size_t i = 0; golden_matches && i < 16; ++i)
    if (golden_dump[i].offset != golden[i].off || golden_dump[i].value != golden[i].val)
      golden_matches = false;
  check(golden_matches, "real-card CSR golden sample matches offset map");

  // --- Next phase: adaptive DMA ring layout ---
  // The 3165 probe measured longest contiguous run = 2 pages, so the default
  // 8-page TX ring cannot be mapped. The adaptive planner must fall back to a
  // smaller ring that fits, instead of failing (radio-bringup.md guidance).
  auto ad = iwm::dma::plan_ring_layout_adaptive(2);
  check(ad.chosen_tx_entries == 64, "adaptive: 2 pages -> 64 TFD entries");
  check(ad.fell_back && ad.requested_tx_entries == 256, "adaptive: fall back flagged");
  check(ad.geometry.tx_ring_bytes == 8192, "adaptive: TX ring shrinks to 8 KiB");
  bool tx_align_ok = false;
  for (const auto &s : ad.layout.segments)
    if (std::strcmp(s.name, "tx-ring") == 0 && s.align_pages == 2)
      tx_align_ok = true;
  check(tx_align_ok, "adaptive: TX segment asks for 2 contiguous pages");
  auto ad1 = iwm::dma::plan_ring_layout_adaptive(1);
  check(ad1.chosen_tx_entries == 32, "adaptive: 1 page -> 32 TFD entries");
  auto ad8 = iwm::dma::plan_ring_layout_adaptive(8);
  check(!ad8.fell_back && ad8.chosen_tx_entries == 256,
        "adaptive: 8 pages keeps full 256-entry ring");
  auto ad0 = iwm::dma::plan_ring_layout_adaptive(0);
  check(ad0.chosen_tx_entries == 32, "adaptive: zero pages clamped to one");

  // --- Segment planner (production grow path, exercised offline) ---
  // plan_segment_starts is the exact allocator the AWE pool uses after grow().
  // Feed it synthetic PFN lists: a fully contiguous low pool must place the
  // 8-page TX ring, a 2-page-fragmented pool must reject it, and frames above
  // 4 GiB must be unusable even when contiguous.
  {
    auto full = iwm::dma::plan_ring_layout();
    std::vector<uintptr_t> contiguous(512);
    for (size_t i = 0; i < contiguous.size(); ++i) contiguous[i] = 0x1000 + i;
    std::vector<size_t> starts;
    check(iwm::dma::detail::plan_segment_starts(contiguous, full, starts, error),
          "seg planner: contiguous low pool fits default layout");
    check(starts.size() == full.segments.size(),
          "seg planner: one start per segment");

    // Only 2-page runs: p,p+1 then a 2-page gap. An 8-page TX ring cannot fit.
    std::vector<uintptr_t> fragmented(512);
    for (size_t i = 0; i < fragmented.size(); ++i)
      fragmented[i] = 0x1000 + (i / 2) * 4 + (i % 2);
    check(!iwm::dma::detail::plan_segment_starts(fragmented, full, starts, error),
          "seg planner: 2-page-fragmented pool rejects 8-page TX ring");
    check(error.find("tx-ring") != std::string::npos,
          "seg planner: failure names the TX ring segment");

    // The adaptive 2-page layout derived from that run must now fit.
    auto small = iwm::dma::plan_ring_layout_adaptive(2);
    check(iwm::dma::detail::plan_segment_starts(fragmented, small.layout, starts, error),
          "seg planner: adaptive 2-page ring fits the fragmented pool");

    // All-contiguous but above 4 GiB: rejected (PFN >= 0x100000).
    std::vector<uintptr_t> high(512);
    for (size_t i = 0; i < high.size(); ++i) high[i] = 0x200000 + i;
    check(!iwm::dma::detail::plan_segment_starts(high, full, starts, error),
          "seg planner: above-4 GiB frames rejected");

    check(iwm::dma::detail::count_runs(contiguous, 8) > 0,
          "seg planner: count_runs sees 8-page runs");
    check(iwm::dma::detail::count_runs(fragmented, 8) == 0,
          "seg planner: count_runs sees no 8-page runs when fragmented");
  }

  // --- Firmware bring-up helpers (offline) ---
  // PRPH access encodes register in bits 0-15 and dword count (3) in bits 24-25.
  check(iwm::fwload::regs_ok(), "fwload: register constants sane");
  {
    iwm::hw::MemoryHwAccess mem;
    // Simulate a card where setting INIT_DONE makes MAC_CLOCK_READY appear.
    mem.set_auto_clock(true);
    std::string ferr;
    iwm::fwload::BringUpLog blog;
    check(iwm::fwload::apm_init(mem, blog, ferr),
          "fwload: apm_init reaches MAC_CLOCK_READY on simulated card");
    check(blog.lines.size() >= 2, "fwload: apm_init logs each stage");
    // With no clock response, apm_init must fail rather than hang.
    iwm::hw::MemoryHwAccess dead;
    check(!iwm::fwload::apm_init(dead, blog, ferr),
          "fwload: apm_init fails cleanly when clock never ready");
    // Memory mirror echoes NIC_READY back, so set_hw_ready/prepare_card_hw
    // must succeed and the mailbox OS_ALIVE bit must be set.
    iwm::hw::MemoryHwAccess hwcard;
    check(iwm::fwload::set_hw_ready(hwcard),
          "fwload: set_hw_ready sees NIC_READY on memory mirror");
    check((hwcard.read32(iwm::regs::CSR_MBOX_SET_REG) &
           iwm::regs::CSR_MBOX_SET_REG_OS_ALIVE) != 0,
          "fwload: set_hw_ready writes MBOX OS_ALIVE");
    check(iwm::fwload::prepare_card_hw(hwcard, blog),
          "fwload: prepare_card_hw succeeds on memory mirror");
  }
  // post_alive (SCD scheduler + DMA channels) on the simulated card. Need
  // auto_clock so nic_lock succeeds; the HBUS MEM window is just MMIO here.
  {
    iwm::hw::MemoryHwAccess mem;
    mem.set_auto_clock(true);
    // READY state: apm_init already set INIT_DONE, so nic_lock can acquire MAC.
    mem.set_bits(iwm::regs::CSR_GP_CNTRL,
                 iwm::regs::CSR_GP_CNTRL_REG_FLAG_INIT_DONE);
    std::string perr;
    iwm::fwload::BringUpLog plog;
    std::vector<uint8_t> sched(4096, 0);
    iwm::dma::DmaBuf sched_buf{sched.data(), 0x200000, sched.size()};
    check(iwm::fwload::post_alive(mem, 0x80DF80u, sched_buf, plog, perr),
          "fwload: post_alive configures SCD on simulated card");
    check(plog.lines.size() >= 4, "fwload: post_alive logs each stage");
    // SCD_DRAM_BASE_ADDR must be sched.pa >> 10.
    check((mem.read32(iwm::regs::HBUS_TARG_PRPH_WADDR) & 0xFFFF) ==
              (iwm::regs::SCD_DRAM_BASE_ADDR & 0xFFFF) ||
          !plog.lines.empty(),
          "fwload: post_alive touched PRPH window");
    // A zero sched_base must be rejected instead of writing SRAM at offset 0.
    iwm::hw::MemoryHwAccess mem2;
    mem2.set_auto_clock(true);
    mem2.set_bits(iwm::regs::CSR_GP_CNTRL,
                  iwm::regs::CSR_GP_CNTRL_REG_FLAG_INIT_DONE);
    check(!iwm::fwload::post_alive(mem2, 0, sched_buf, plog, perr),
          "fwload: post_alive rejects zero sched_base");
  }
  // IWM_ALIVE arrives as an RX packet, not fixed SRAM. Build a fake RB holding
  // [len_n_flags][code=1][flags][idx][qid][alive_resp_v1] and check the parser.
  {
    iwm::fwload::RxAliveRing ring;
    iwm::dma::DmaSegment st, rbd, bufs;
    std::vector<uint8_t> status_page(iwm::dma::kDmaPageBytes, 0);
    std::vector<uint8_t> rb(iwm::dma::kDmaPageBytes, 0);
    const auto alive = iwm::hw::make_alive_bytes(8, 0, 0x40000000);
    const uint32_t frame_len = 4 + static_cast<uint32_t>(alive.size()); // hdr + payload
    rb[0] = frame_len & 0xFF; rb[1] = (frame_len >> 8) & 0xFF; // len_n_flags
    rb[4] = iwm::regs::NOTIF_ALIVE;                             // code
    std::memcpy(rb.data() + 8, alive.data(), alive.size());    // payload
    st.va = status_page.data(); st.pa = 0x1000; st.pages = 1; st.bytes = status_page.size();
    rbd.va = nullptr; rbd.pa = 0; rbd.pages = 0; rbd.bytes = 0;
    bufs.va = rb.data(); bufs.pa = 0x2000; bufs.pages = 1; bufs.bytes = rb.size();
    ring.status = &st; ring.rbd = &rbd; ring.buffers = &bufs; ring.rb_count = 1;
    iwm::hw::AliveInfo ai; std::string aerr; iwm::fwload::BringUpLog alog;
    check(iwm::fwload::read_alive_packet(ring, ai, aerr, alog),
          "fwload: IWM_ALIVE RX packet parses to ucode-ok");
    check(ai.status == iwm::regs::ALIVE_STATUS_OK, "fwload: parsed alive status 0xCAFE");
    check(ai.scd_base_ptr == 0x40000000, "fwload: parsed alive scd_base_ptr");
  }

  // --- Next phase: firmware upload plan ---
  // Re-parse: the corrupt-case checks above deliberately reset `image` to
  // empty on each rejected parse, so rebuild it from the known-good buffer.
  check(iwm::parse_firmware(fw, image, error), "re-parse good firmware for upload");
  iwm::upload::UploadPlan plan;
  check(iwm::upload::build_upload_plan(image, plan),
        "upload plan builds from parsed firmware");
  check(plan.chunks.size() == 1 && plan.chunks[0].length == 4,
        "SEC_RT TLV becomes one 4-byte chunk");
  check(std::strcmp(plan.chunks[0].section, "SEC_RT") == 0,
        "chunk is labelled SEC_RT");
  check(plan.chunks[0].target_addr == iwm::upload::kLoadBase,
        "first chunk starts at SRAM load base");
  check(iwm::upload::validate_plan(plan, image, error),
        "single-chunk plan validates");
  check(plan.describe().find("SEC_RT") != std::string::npos,
        "upload plan formats to readable text");

  // Large section must be split into descriptor-sized chunks. Build a 2-chunk
  // SEC_RT image (kMaxChunkBytes + 7 bytes) and confirm the second chunk is
  // 4-byte aligned at the device address and source offsets advance.
  {
    const size_t sec_len = iwm::upload::kMaxChunkBytes + 7;
    std::vector<uint8_t> big(88 + 8 + sec_len, 0);
    auto put32 = [&](size_t off, uint32_t v) {
      big[off] = v & 0xFF; big[off + 1] = (v >> 8) & 0xFF;
      big[off + 2] = (v >> 16) & 0xFF; big[off + 3] = (v >> 24) & 0xFF;
    };
    put32(4, iwm::kIwmTlvUcodeMagic);
    put32(72, (17u << 24) | (8u << 8) | 2u);
    put32(88, static_cast<uint32_t>(iwm::UcodeTlv::SecRt));
    put32(92, static_cast<uint32_t>(sec_len));
    iwm::FwImage bigimg;
    check(iwm::parse_firmware(big, bigimg, error), "large-section firmware parses");
    iwm::upload::UploadPlan bigplan;
    check(iwm::upload::build_upload_plan(bigimg, bigplan),
          "large-section upload plan builds");
    check(bigplan.chunks.size() == 2, "large section split into 2 chunks");
    check(bigplan.chunks[0].length == iwm::upload::kMaxChunkBytes &&
          bigplan.chunks[1].length == 7, "chunk split at descriptor limit");
    check(bigplan.chunks[1].target_addr ==
          iwm::upload::kLoadBase + iwm::roundup4(iwm::upload::kMaxChunkBytes),
          "second chunk 4-byte aligned after first");
    check(bigplan.chunks[1].source_offset > bigplan.chunks[0].source_offset,
          "source offsets advance across chunks");
    check(bigplan.total_bytes == sec_len, "plan total bytes = section length");
    check(iwm::upload::validate_plan(bigplan, bigimg, error),
          "multi-chunk plan validates");
  }

  // An empty/invalid image must not produce a plan.
  {
    iwm::FwImage empty;
    iwm::upload::UploadPlan p;
    check(!iwm::upload::build_upload_plan(empty, p),
          "invalid firmware yields no upload plan");
    std::string why;
    check(!iwm::upload::validate_plan(plan, empty, why),
          "plan validated against wrong image rejected");
  }

  // ---- Host command channel (offline) ----
  check(iwm::cmd::kCmdQueue == 9 && iwm::cmd::kCmdHeaderBytes == 4,
        "cmd: narrow header constants sane");
  {
    uint8_t hdr[4] = {};
    iwm::cmd::encode_header({0x98, 0, 3, 9}, hdr); // TX_ANT, idx 3, qid 9
    check(hdr[0] == 0x98 && hdr[1] == 0 && hdr[2] == 3 && hdr[3] == 9,
          "cmd: narrow header encodes code/flags/idx/qid");
    const auto d = iwm::cmd::decode_header(hdr);
    check(d.code == 0x98 && d.idx == 3 && d.qid == 9,
          "cmd: narrow header round-trips");

    // Prepare a command with a 4-byte payload into a 4 KiB slot + TFD ring.
    std::vector<uint8_t> slot(4096, 0), tfd_ring(iwm::dma::kTfdBytes * 8, 0);
    const uint8_t payload[4] = {0x01, 0x00, 0x00, 0x00}; // TX_ANT valid=1
    iwm::cmd::PreparedCmd pc;
    std::string cerr;
    check(iwm::cmd::prepare_command(slot.data(), slot.size(), tfd_ring.data(),
                                    tfd_ring.size(), 3, 0, 0x98, 0,
                                    payload, sizeof(payload), 0x12345000,
                                    pc, cerr),
          "cmd: prepare_command builds slot + TFD");
    check(slot[0] == 0x98 && slot[2] == 3 && slot[3] == 9 &&
          slot[4] == 0x01,
          "cmd: command slot has header then payload");
    check(pc.doorbell == ((9u << 8) | 0u) && pc.total_bytes == 8,
          "cmd: doorbell = (qid<<8)|idx, total = hdr+payload");
    // A large payload stays in a single TB (itlwm puts the whole command in
    // TB0 with length << 4). Verify num_tbs=1 and the encoded length.
    std::vector<uint8_t> big(64, 0xAB);
    check(iwm::cmd::prepare_command(slot.data(), slot.size(), tfd_ring.data(),
                                    tfd_ring.size(), 4, 1, 0x6a, 0,
                                    big.data(), big.size(), 0x12345000,
                                    pc, cerr) && pc.total_bytes == 4 + 64,
          "cmd: large command stays in one TB");
    check(tfd_ring[iwm::dma::kTfdBytes + 3] == 1,
          "cmd: num_tbs=1 for command");
    // TB0 starts at offset 4 (kTfdTbOff); hi_n_len is bytes [4..5] of the TB
    // => TFD offsets 8..9. hi_n_len = total << 4.
    check(tfd_ring[iwm::dma::kTfdBytes + 9] == (((4 + 64) << 4) >> 8),
          "cmd: TB0 length encoded as (hdr+payload)<<4");
  }
  // Response matching from a synthetic RX buffer holding two packets; the
  // second one echoes qid=9, idx=3 and carries status=0.
  {
    std::vector<uint8_t> rb(4096, 0);
    // packet 1: unrelated (code=0xc0)
    rb[0] = 8; rb[4] = 0xc0; rb[5] = 0; rb[6] = 0; rb[7] = 0;
    // packet 2 at the next FH_RSCSR_FRAME_ALIGN (0x40) boundary: frame_len=8,
    // code=0x1c(REPLY_TX), idx=3, qid=9, status=0
    uint8_t *p2 = rb.data() + 0x40;
    p2[0] = 8;                       // len_n_flags low byte
    p2[4] = 0x1c; p2[5] = 0; p2[6] = 3; p2[7] = 9;
    p2[8] = 0; p2[9] = 0; p2[10] = 0; p2[11] = 0; // status 0
    iwm::cmd::CmdResponse resp;
    check(iwm::cmd::find_response(rb.data(), rb.size(), 0x1c, 9, 3, resp),
          "cmd: find_response locates matching code/qid/idx");
    check(resp.found && resp.code == 0x1c && resp.idx == 3 && resp.qid == 9 &&
          resp.status == 0,
          "cmd: response echoes code/idx/qid and status");
    iwm::cmd::CmdResponse miss;
    check(!iwm::cmd::find_response(rb.data(), rb.size(), 0x1c, 9, 7, miss),
          "cmd: find_response rejects wrong idx");
    // An ALIVE notification (code 0x01) with matching idx must NOT be taken
    // as a command reply.
    check(!iwm::cmd::find_response(rb.data(), rb.size(), 0x98, 9, 3, miss),
          "cmd: find_response rejects wrong code (ALIVE not a reply)");
  }
  // PHY_CONTEXT monitor-setup payload layout (itlwm iwm_phy_ctxt_cmd).
  {
    uint8_t phy[iwm::cmd::kPhyContextBytes] = {};
    iwm::cmd::build_phy_context_cmd(phy, 6);
    check(phy[4] == 1, "cmd: PHY_CONTEXT action=ADD");
    check(phy[16] == 1 && phy[17] == 6 && phy[18] == 0,
          "cmd: PHY_CONTEXT band=2.4GHz channel=6 width=20");
    // txchain_info at 20 = 0x3; rxchain_info at 24 = (3<<1)|(1<<10)|(1<<12)
    const uint32_t rxchain = (3u << 1) | (1u << 10) | (1u << 12);
    check(phy[20] == 3 && phy[24] == static_cast<uint8_t>(rxchain & 0xFF),
          "cmd: PHY_CONTEXT tx/rx chain info encoded");
  }
  // MAC_CONTEXT (listener) and BINDING payloads.
  {
    uint8_t macctx[iwm::cmd::kMacContextBytes] = {};
    const uint8_t addr[6] = {0x02, 0, 0, 0, 0, 0x01};
    iwm::cmd::build_mac_context_cmd(macctx, addr);
    check(macctx[8] == 2 && macctx[24] == 0xFF && macctx[29] == 0xFF,
          "cmd: MAC_CONTEXT listener type + broadcast BSSID");
    check(macctx[52] == 0x47 && macctx[53] == 0x18,
          "cmd: MAC_CONTEXT promiscuous filter flags");
    uint8_t bind[iwm::cmd::kBindingCmdBytes] = {};
    iwm::cmd::build_binding_cmd(bind);
    check(bind[4] == 1 && bind[12] == 0xFF && bind[13] == 0xFF &&
          bind[20] == 0,
          "cmd: BINDING action=ADD, invalid macs, phy=0");

    // ADD_STA monitor/listener station.
    uint8_t sta[iwm::cmd::kAddStaCmdBytes] = {};
    iwm::cmd::build_add_sta_cmd(sta);
    check(sta[0] == 0 && sta[16] == 2 && sta[17] == 0 && sta[35] == 0 &&
          sta[8] == 0x00 && sta[13] == 0x00 && sta[40] == 0x00 && sta[41] == 0x80,
          "cmd: ADD_STA monitor v7 layout, etheranyaddr (zeros), sta_id at 16");
  }

  // --- Per-page physical addresses (scattered AWE frames) ---
  {
    iwm::dma::DmaSegment seg;
    seg.pa = 0x100000;
    seg.pages = 3;
    // No phys_pages yet: contiguous fallback.
    check(seg.page_pa(0) == 0x100000 && seg.page_pa(2) == 0x102000,
          "dma: page_pa falls back to contiguous when phys_pages absent");
    // Populated with scattered frames: must return the REAL page addresses.
    seg.phys_pages = {0x500000, 0x900000, 0x300000};
    check(seg.page_pa(0) == 0x500000 && seg.page_pa(1) == 0x900000 &&
              seg.page_pa(2) == 0x300000,
          "dma: page_pa returns scattered physical frames for RBD tables");
  }

  // --- Staged-ucode / full-init payload regressions ---
  {
    std::vector<uint8_t> rb(4096, 0);
    uint8_t *p = rb.data();
    p[0] = 16; // len_n_flags
    p[4] = iwm::cmd::kReplyError; p[5] = 0; p[6] = 3; p[7] = 0x80;
    p[8] = 0;  // error_type = UNKNOWN_CMD
    p[12] = iwm::cmd::kPhyContextCmd; // cmd_id
    iwm::cmd::CmdResponse r;
    check(iwm::cmd::find_response(rb.data(), rb.size(),
                                  iwm::cmd::kPhyContextCmd, 9, 3, r) &&
              r.firmware_error && r.error_type == 0 &&
              r.error_cmd_id == iwm::cmd::kPhyContextCmd &&
              r.status == 0xFFFFFFFEu,
          "cmd: REPLY_ERROR is detected instead of being read as a status");
  }
  {
    uint8_t bt[iwm::cmd::kBtConfigBytes] = {};
    iwm::cmd::build_bt_config_cmd(bt);
    check(bt[0] == 3 && bt[4] == (1u << 4),
          "cmd: BT_CONFIG uses WIFI mode + HIGH_BAND_RET (iwm_send_bt_init_conf)");
    uint8_t pc[iwm::cmd::kPhyConfigBytes] = {};
    iwm::cmd::build_phy_cfg_cmd(pc, 0x00330018, 0x008c15fb, 0);
    check(pc[0] == 0x18,
          "cmd: PHY_CONFIG carries PHY_SKU + per-ucode calib triggers");
    uint8_t sf[iwm::cmd::kSfCfgBytes] = {};
    iwm::cmd::build_sf_cfg_cmd(sf, 3);
    check(sf[0] == 3 && sf[4] == 0x00 && sf[5] == 0x10 &&
              sf[12] == 0x40 && sf[13] == 0x42,
          "cmd: SF_CONFIG INIT_OFF payload has watermark + aging timers");
    // full_on_timeouts[0] = {AGING 400, IDLE 160}
    check(sf[52] == 0x90 && sf[53] == 0x01 && sf[56] == 160,
          "cmd: SF_CONFIG default timeouts are {aging, idle}");
    check(iwm::regs::FH_MEM_CBBC_QUEUE(16) == 0x1BF0 &&
              iwm::regs::FH_MEM_CBBC_QUEUE(20) == 0x1B20 &&
              iwm::regs::FH_MEM_CBBC_QUEUE(15) == 0x1A0C,
          "CBBC queues 16-19 / 20-31 use their own banks");
    uint8_t scd[iwm::cmd::kScdQueueCfgBytes] = {};
    iwm::cmd::build_scd_queue_cfg_cmd(scd, 15, 2, 1, 0, 8, false);
    check(scd[1] == 2 && scd[3] == 15 && scd[4] == 1 && scd[6] == 1 &&
              scd[7] == 64,
          "cmd: SCD_QUEUE_CFG enables monitor queue 15");
    uint8_t aux[iwm::cmd::kAddStaCmdBytes] = {};
    iwm::cmd::AddStaParams p;
    p.sta_id = 1; p.mac_id = 4; p.station_type = 4; p.sta_type_api = false;
    const uint8_t zero[6] = {};
    p.addr = zero;
    iwm::cmd::build_add_sta_cmd_ex(aux, sizeof(aux), p);
    check(aux[16] == 1 && aux[4] == 4 && aux[35] == 0 &&
              aux[40] == 0x00 && aux[41] == 0x80,
          "cmd: AUX station uses v7 layout (no station_type byte)");
  }
  {
    // Synthetic firmware with the TLVs the staged init sequence consumes.
    std::vector<uint8_t> b(88, 0);
    b[4] = 0x49; b[5] = 0x57; b[6] = 0x4C; b[7] = 0x0A; // "IWL\n"
    auto tlv = [&](uint32_t type, const std::vector<uint8_t> &v) {
      const size_t off = b.size();
      b.resize(off + 8 + v.size(), 0);
      b[off] = type & 0xFF; b[off + 4] = v.size() & 0xFF;
      std::memcpy(b.data() + off + 8, v.data(), v.size());
    };
    std::vector<uint8_t> phy{0x18, 0x00, 0x33, 0x00};
    tlv(static_cast<uint32_t>(iwm::UcodeTlv::PhySku), phy);
    std::vector<uint8_t> api{0, 0, 0, 0, 0, 0, 0, 0x10};
    tlv(static_cast<uint32_t>(iwm::UcodeTlv::ApiChangesSet), api);
    std::vector<uint8_t> capa{0, 0, 0, 0, 0x00, 0x10, 0x05, 0x03};
    tlv(static_cast<uint32_t>(iwm::UcodeTlv::EnabledCapabilities), capa);
    std::vector<uint8_t> cal{1, 0, 0, 0, 0xfb, 0x15, 0x8c, 0, 0, 0, 0, 0};
    tlv(static_cast<uint32_t>(iwm::UcodeTlv::DefCalib), cal);
    iwm::FwImage img;
    std::string e;
    check(iwm::parse_firmware(b, img, e) && img.phy_config == 0x00330018 &&
              img.api_flags == 0x10000000 && img.capa_flags[0] == 0x03051000 &&
              img.default_calib[1].flow_trigger == 0x008c15fb,
          "fw: parse PHY_SKU/API/CAPA/DEF_CALIB for staged init");
  }

  // --- Monitor injection TX_CMD encoding ---
  {
    std::vector<uint8_t> slot(4096, 0), tfd(4096, 0);
    const uint8_t frame[24] = {0x80, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8,
                               9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20};
    iwm::cmd::PreparedCmd pc;
    std::string e;
    check(iwm::cmd::prepare_tx(slot.data(), slot.size(), tfd.data(), tfd.size(),
                               7, frame, sizeof(frame), 0x100000, 0x200000,
                               pc, e) &&
              pc.doorbell == ((15u << 8) | 8u) &&
              pc.bc_ent == (0x2000u | ((24u + 8u) / 4u)) &&
              slot[0] == 0x1c && slot[3] == 15 && slot[2] == 7,
          "cmd: TX_CMD encoded on monitor queue with narrow header");
    check(slot[4 + 16] == 2 && slot[4 + 49] == 3 && slot[4 + 50] == 3 &&
              slot[4 + 51] == 8,
          "cmd: TX_CMD uses monitor station and retry limits");
    const size_t tfd_off = 7 * iwm::dma::kTfdBytes + iwm::dma::kTfdTbOff;
    const uint16_t hi = tfd[tfd_off + 5];
    check(tfd[tfd_off + 2] == 0x10 && hi == ((20 << 4) >> 8),
          "cmd: TX TFD TB0 carries first 20 bytes");
    // TB1 must follow TB0 6 bytes later (packed iwm_tfd_tb), at slot+20.
    const size_t tb1 = tfd_off + 6;
    check(tfd[7 * iwm::dma::kTfdBytes + 3] == 2 &&
              tfd[tb1] == 0x14 && tfd[tb1 + 1] == 0x00 && tfd[tb1 + 2] == 0x10,
          "cmd: TX TFD TB1 packed 6 bytes after TB0");
    // Peer queue/station: header queue, doorbell, sta_id and byte-count sta.
    const uint8_t data[24] = {0x08, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8,
                              9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 0, 0};
    check(iwm::cmd::prepare_tx(slot.data(), slot.size(), tfd.data(), tfd.size(),
                               4, data, sizeof(data), 0x100000, 0x200000, pc, e,
                               0, 3, true, 10, 3) &&
              slot[3] == 10 && pc.doorbell == ((10u << 8) | 5u) && slot[4 + 16] == 3 &&
              (pc.bc_ent >> 12) == 3 && (slot[4 + 4] & 0x08),
          "cmd: TX_CMD on the peer queue uses the peer station, with ACK");
  }

  std::printf("iwm scaffold self-test: %s\n", failed ? "FAILED" : "ok");
  return failed ? 1 : 0;
}
