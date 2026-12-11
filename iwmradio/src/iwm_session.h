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
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "awdl_policy.h"
#include "awdl_rate.h"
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

  void set_country(const std::string &cc) { _country = cc; }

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

    // Lock a large scan batch and grow until the WHOLE layout fits, using the
    // exact policy of the verified one-shot probe path. The old condition
    // `runs_of(8) < 3` was already satisfied on the 3165 (3 runs of 18 pages)
    // so it never grew past the 208 sub-4 GiB pages from init(); a 256-page
    // rx-buffers segment alone could not fit. `fits()` runs the same best-fit
    // allocator as map() and is the only correct stop condition.
    constexpr size_t kScanPages = 262144;   // 1 GiB per grow step
    constexpr size_t kMinGrowPages = 16384; // 64 MiB minimum useful step
    constexpr size_t kLastGrowPages = 1024; // 4 MiB final partial step
    constexpr int kGrowRounds = 12;
    if (!_pool.init(kScanPages, 1, error)) {
      L("session: AWE pool failed: " + error); return false;
    }
    build_layout(); // needed by fits() before the grow loop
    bool took_last = false;
    for (int round = 0; round < kGrowRounds && !_pool.fits(_layout, error); ++round) {
      const uint64_t locked = uint64_t(_pool.pages_locked()) * kDmaPageBytes;
      const uint64_t avail = AweDmaPool::available_bytes();
      const uint64_t reserve = std::max<uint64_t>(1024ULL << 20, (locked + avail) / 4);
      const uint64_t headroom = avail > reserve ? avail - reserve : 0;
      const size_t step = static_cast<size_t>(
          std::min<uint64_t>(kScanPages, headroom / kDmaPageBytes));
      if (step < kMinGrowPages) {
        if (step >= kLastGrowPages && !took_last) {
          took_last = true;
          if (!_pool.grow(step, error)) { L("session: DMA grow: " + error); break; }
        } else {
          L("session: DMA: not locking more; Windows has " +
            std::to_string(avail >> 20) + " MiB free");
          break;
        }
      } else if (!_pool.grow(step, error)) {
        L("session: DMA grow: " + error); break;
      }
    }
    std::string fit_error;
    const bool fit_ok = _pool.fits(_layout, fit_error);
    L("session: DMA " + std::to_string(_pool.pages_locked()) + " pages, longest run " +
      std::to_string(_pool.longest_run()) + ", 8-page runs " + std::to_string(_pool.runs_of(8)) +
      ", layout " + (fit_ok ? "fits" : "NOT fit: " + fit_error));

    if (!_pool.map(_layout, error)) { L("session: AWE map failed: " + error); return false; }

    _scratch = seg_buf("fw-scratch");
    _rx.status = seg("rx-status");
    _rx.rbd = seg("rx-rbd");
    _rx.buffers = seg("rx-buffers");
    _rx.rb_count = kRxRingEntries;
    const DmaSegment *cmd_ring_seg = seg("cmd-ring");
    uint64_t cmd_ring_pa = cmd_ring_seg && cmd_ring_seg->mapped() ? cmd_ring_seg->pa : 0;
    const DmaSegment *kw_seg = seg("kw");
    if (kw_seg && kw_seg->va) std::memset(kw_seg->va, 0, kw_seg->bytes);
    _kw_pa = kw_seg && kw_seg->mapped() ? kw_seg->pa : 0;

    // Queue plan. DQA_SUPPORT (capa 12) ucode on the AC 3168 asserted
    // BAD_COMMAND on BINDING in legacy queue mode; Linux (DQA mandatory since
    // 4.14) and OpenBSD iwm always run it in DQA mode: command queue 0, AUX
    // 1, monitor inject 2, plus DQA_ENABLE_CMD. The 3165 keeps the legacy
    // plan it was brought up with (queue 9 / 15).
    _dqa = _proxy.device() == regs::kDevice3168 && (_image.capa_flags[0] & (1u << 12));
    regs::g_cmd_queue = _dqa ? 0 : regs::CMD_QUEUE_ID;
    regs::g_aux_queue = _dqa ? 1 : 15;
    regs::g_tx_queue = _dqa ? 2 : 15;
    L(std::string("session: queues ") + (_dqa ? "DQA" : "legacy") + " (cmd " +
      std::to_string(regs::g_cmd_queue) + ", aux " + std::to_string(regs::g_aux_queue) +
      ", inject " + std::to_string(regs::g_tx_queue) + ")");

    // Stage 1: load the INIT ucode. itlwm always starts hardware once with
    // INIT, runs a short calibration command sequence, then stops/restarts and
    // loads the REGULAR (runtime) ucode. Uploading both images in one shot left
    // the card in INIT state: it accepted TX_ANT but rejected PHY_CONTEXT with
    // REPLY_ERROR/UNKNOWN_CMD, so no 802.11 frames ever reached the RX ring.
    fwload::Result r = fwload::bring_up(_access, _image, _scratch, &_rx,
                                        cmd_ring_pa, fwload::UcodeType::Init, _kw_pa);
    for (const auto &line : r.log.lines) L(line);
    if (!r.ok()) { error = "INIT bring_up: " + r.error; L(error); return false; }
    L("INIT ucode ALIVE/READY ok");
    _err_table = r.error_table;

    DmaBuf sched = seg_buf("sched");
    fwload::BringUpLog plog;
    if (!fwload::post_alive(_access, r.sched_base, sched, plog, error)) {
      for (const auto &line : plog.lines) L(line);
      L("INIT post_alive failed: " + error); return false;
    }
    for (const auto &line : plog.lines) L(line);
    L("INIT post_alive ok");

    // Host command channel (queue 9). The TFD ring base was programmed by
    // start_hw(); program_base() reasserts it after each hardware reset.
    const DmaSegment *cmd_slots = seg("cmd-slots");
    const DmaSegment *sched_seg = seg("sched");
    if (!cmd_ring_seg || !cmd_slots || !sched_seg) {
      error = "command DMA regions not mapped"; return false;
    }
    DmaBuf ring{cmd_ring_seg->va, cmd_ring_seg->pa, cmd_ring_seg->bytes};
    DmaBuf slots{cmd_slots->va, cmd_slots->pa, cmd_slots->bytes};
    DmaBuf sched2{sched_seg->va, sched_seg->pa, sched_seg->bytes};
    _cmd.reset(new cmd::CommandChannel(_access, ring, slots, sched2,
                                       &cmd_slots->phys_pages, kRingEntries));
    _cmd->program_base();

    // iwm_run_init_mvm_ucode: BT config -> SF off -> TX antennas -> PHY config.
    const bool sta_type_api = (_image.api_flags & kUcodeApiStaType) != 0;
    _sta_type_api = sta_type_api;
    // Valid antennas come from the firmware's PHY_SKU (FW_PHY_CFG_TX_CHAIN /
    // RX_CHAIN, bits 16-19 / 20-23), as iwm_fw_valid_tx_ant() does. The 3165
    // is 2x2 (0x3); the AC 3168 is 1x1 (0x1) and must not be told about B.
    _valid_tx = static_cast<uint8_t>((_image.phy_config >> 16) & 0xF);
    _valid_rx = static_cast<uint8_t>((_image.phy_config >> 20) & 0xF);
    if (!_valid_tx) _valid_tx = 0x3;
    if (!_valid_rx) _valid_rx = 0x3;
    {
      char b[64];
      std::snprintf(b, sizeof(b), "antennas: tx=0x%X rx=0x%X", _valid_tx, _valid_rx);
      cmd::g_tx_ant = static_cast<uint8_t>(_valid_tx);
      L(b);
    }
    const uint8_t ant[4] = {_valid_tx, 0, 0, 0};
    uint8_t bt[cmd::kBtConfigBytes] = {};
    cmd::build_bt_config_cmd(bt);
    if (!send_checked(cmd::kBtConfig, bt, sizeof(bt), "INIT BT_CONFIG", error)) return false;
    uint8_t sf[cmd::kSfCfgBytes] = {};
    cmd::build_sf_cfg_cmd(sf, 3 /* IWM_SF_INIT_OFF */);
    if (!send_checked(cmd::kSfCfgCmd, sf, sizeof(sf), "INIT SF_CONFIG", error)) return false;
    if (!send_checked(cmd::kTxAntConfigCmd, ant, sizeof(ant), "INIT TX_ANT", error)) return false;
    uint8_t phy_cfg[cmd::kPhyConfigBytes] = {};
    cmd::build_phy_cfg_cmd(phy_cfg, _image.phy_config,
                           _image.default_calib[1].flow_trigger,
                           _image.default_calib[1].event_trigger);
    if (!send_checked(cmd::kPhyConfigCmd, phy_cfg, sizeof(phy_cfg), "INIT PHY_CONFIG", error)) return false;
    // The INIT ucode now calibrates and reports each result as a
    // CALIB_RES_NOTIF_PHY_DB packet, then INIT_COMPLETE. Keep them: the
    // REGULAR ucode needs them back (PHY_DB_CMD) before any PHY context, or
    // it asserts on PHY_CONTEXT (seen on the AC 3168: error_id 0x14FE).
    collect_phy_db();

    // Stage 2: stop the INIT image, restart hardware, load the REGULAR ucode.
    fwload::BringUpLog stop_log;
    fwload::stop_device(_access, stop_log);
    for (const auto &line : stop_log.lines) L(line);
    fwload::BringUpLog rt_log;
    if (!fwload::start_hw(_access, rt_log, error, cmd_ring_pa, _kw_pa)) {
      for (const auto &line : rt_log.lines) L(line);
      L("REGULAR start_hw failed: " + error); return false;
    }
    fwload::Result rr = fwload::load_ucode_wait_alive(
        _access, _image, fwload::UcodeType::Regular, _scratch, &_rx,
        rt_log, error);
    for (const auto &line : rt_log.lines) L(line);
    if (!rr.ok()) { error = "REGULAR bring_up: " + (rr.error.empty() ? error : rr.error); L(error); return false; }
    _err_table = rr.error_table;
    L("REGULAR ucode ALIVE/READY ok");

    fwload::BringUpLog plog2;
    if (!fwload::post_alive(_access, rr.sched_base, sched, plog2, error)) {
      for (const auto &line : plog2.lines) L(line);
      L("REGULAR post_alive failed: " + error); return false;
    }
    for (const auto &line : plog2.lines) L(line);
    _cmd->reset();          // REGULAR ucode reload cleared the firmware queue
    _cmd->program_base();
    if (_dqa) {
      // iwm_nic_tx_init gives every TX queue a real (empty) TFD ring. Point
      // all non-command queues at the zeroed inject ring instead of leaving
      // their CBBC at 0, so the ucode never fetches from physical page 0.
      const DmaSegment *txr = seg("tx-ring");
      if (txr && txr->va && fwload::nic_lock(_access)) {
        std::memset(txr->va, 0, txr->bytes);
        for (unsigned q = 0; q < 31; ++q) {
          if (q == regs::g_cmd_queue) continue;
          _access.write32(regs::FH_MEM_CBBC_QUEUE(q),
                          static_cast<uint32_t>((txr->pa >> 8) & 0x0FFFFFFFu));
        }
        fwload::nic_unlock(_access);
        L("nic: TX queues 0-30 (except cmd) -> empty ring");
      }
    }
    // The runtime uCode needs a moment after RELEASE before it services host
    // commands (itlwm sleeps after run_init_mvm_ucode). Without this the first
    // command's reply is missed. Clear INIT-phase replies from the RX buffers
    // so find_response() only sees replies from the REGULAR image.
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    if (_rx.buffers && _rx.buffers->va)
      std::memset(_rx.buffers->va, 0, _rx.buffers->bytes);
    // From here on hand consumed RBs back to the hardware before every
    // command, as iwm_notif_intr does. arm_rx left the write pointer where
    // it was and nothing advanced it during bring-up, so a long command
    // sequence (PHY DB + DQA queues + contexts) could run the 3168's ucode
    // out of receive buffers mid-reply.
    capture_rx_baseline();
    _recycle_rx = true;
    // While waiting for a reply, hand RBs back only when most are used up
    // (clearing a just-closed RB could drop the reply being waited for).
    _cmd->on_wait = [this] {
      if (_recycle_rx && rx_backlog() > _rx.rb_count * 5 / 8) recycle_rx();
    };
    if (_dqa) {
      fwload::g_hold_mac_access = false;
      if (fwload::nic_lock(_access)) {
        fwload::g_hold_mac_access = true;
        L("nic: holding MAC access for the REGULAR command sequence");
      } else {
        L("nic: WARNING could not take MAC access for the REGULAR sequence");
      }
    }

    // Runtime init sequence (iwl_mvm_up / iwm_init_hw): SF INIT_OFF (Linux
    // iwl_mvm_sf_update from SF_UNINIT), TX_ANT, PHY_DB, PHY_CONFIG, BT_CONFIG.
    if (_dqa) {
      cmd::build_sf_cfg_cmd(sf, 3 /* IWM_SF_INIT_OFF */);
      if (!send_checked(cmd::kSfCfgCmd, sf, sizeof(sf), "SF_CONFIG INIT_OFF", error)) return false;
    }
    if (!send_checked(cmd::kTxAntConfigCmd, ant, sizeof(ant), "TX_ANT", error)) return false;
    if (!send_phy_db(error)) return false;
    cmd::build_phy_cfg_cmd(phy_cfg, _image.phy_config,
                           _image.default_calib[0].flow_trigger,
                           _image.default_calib[0].event_trigger);
    if (!send_checked(cmd::kPhyConfigCmd, phy_cfg, sizeof(phy_cfg), "PHY_CONFIG", error)) return false;
    if (!send_checked(cmd::kBtConfig, bt, sizeof(bt), "BT_CONFIG", error)) return false;

    // iwm_send_dqa_cmd: DQA_ENABLE_CMD (DATA_PATH_GROUP 5, opcode 0) is a
    // wide command: [opcode][group][idx][qid] + {le16 len, u8 reserved,
    // u8 version} + {le32 cmd_queue}. CommandChannel writes the first 4 bytes
    // (flags = group id), so the payload carries the rest of the header.
    if (_dqa) {
      const uint8_t dqa[8] = {4, 0, 0, 0, static_cast<uint8_t>(regs::g_cmd_queue), 0, 0, 0};
      std::string derr;
      const uint32_t st = _cmd->send(0x00, 0x05, dqa, sizeof(dqa), false,
                                     *_rx.buffers, _rx.rb_count, derr);
      sleep_us_ms(5);
      const uint32_t ci = _access.read32(regs::CSR_INT);
      if (st == 0xFFFFFFFFu || (ci & (regs::CSR_INT_BIT_SW_ERR | regs::CSR_INT_BIT_HW_ERR))) {
        L("DQA_ENABLE -> failed: " + derr);
        dump_fw_error();
        error = "firmware error after DQA_ENABLE";
        return false;
      }
      L("DQA_ENABLE sent (cmd queue " + std::to_string(regs::g_cmd_queue) + ")");
    }

    // AUX station + AC queue, then the monitor inject queue. Without a station
    // and an enabled queue the uCode has nowhere to route RX frames.
    if (_dqa) {
      // iwm_add_aux_sta DQA path: iwm_enable_txq(AUX_STA_ID, DQA_AUX_QUEUE,
      // TX_FIFO_MCAST, tid IWM_MAX_TID_COUNT) = WRPTR reset + SCD_QUEUE_CFG.
      if (fwload::nic_lock(_access)) {
        _access.write32(regs::HBUS_TARG_WRPTR, (regs::g_aux_queue << 8) | 0);
        fwload::nic_unlock(_access);
      }
      uint8_t auxq[cmd::kScdQueueCfgBytes] = {};
      cmd::build_scd_queue_cfg_cmd(auxq, static_cast<uint8_t>(regs::g_aux_queue), 1,
                                   5 /* IWM_TX_FIFO_MCAST */, 0, 8, false);
      if (!send_checked(cmd::kScdQueueCfg, auxq, sizeof(auxq),
                        "SCD_QUEUE_CFG aux", error)) return false;
    } else {
      fwload::enable_ac_txq(_access, rr.sched_base, 15, 5 /* IWM_TX_FIFO_MCAST */, plog2);
      for (const auto &line : plog2.lines) L(line);
    }
    uint8_t aux[cmd::kAddStaCmdBytes] = {};
    cmd::AddStaParams auxp;
    auxp.sta_id = 1;       // IWM_AUX_STA_ID
    auxp.mac_id = 4;       // IWM_MAC_INDEX_AUX
    auxp.station_type = 4; // IWM_STA_AUX_ACTIVITY
    auxp.queue_mask = 1u << regs::g_aux_queue;
    auxp.sta_type_api = sta_type_api;
    const uint8_t zero_addr[6] = {};
    auxp.addr = zero_addr;
    cmd::build_add_sta_cmd_ex(aux, sizeof(aux), auxp);
    if (!send_checked(cmd::kAddSta, aux, sta_type_api ? sizeof(aux) : sizeof(aux) - 4,
                      "ADD_STA aux", error, true)) return false;
    // Inject queue -> monitor station. On the DQA path this follows Linux
    // (iwl_mvm_add_snif_sta after binding + quota), further down.
    auto enable_monitor_queue = [&]() -> bool {
      uint8_t scdq[cmd::kScdQueueCfgBytes] = {};
      if (_dqa && fwload::nic_lock(_access)) {
        _access.write32(regs::HBUS_TARG_WRPTR, (regs::g_tx_queue << 8) | 0);
        fwload::nic_unlock(_access);
      }
      cmd::build_scd_queue_cfg_cmd(scdq, static_cast<uint8_t>(regs::g_tx_queue), 2,
                                   1 /* IWM_TX_FIFO_BE */, 0, 8, false);
      return send_checked(cmd::kScdQueueCfg, scdq, sizeof(scdq),
                          "SCD_QUEUE_CFG monitor", error);
    };
    if (!_dqa && !enable_monitor_queue()) return false;

    // PHY contexts (3 on 7000-series), listener MAC, binding, monitor station.
    for (uint8_t id = 0; id < 3; ++id) {
      uint8_t phy[cmd::kPhyContextBytes] = {};
      cmd::build_phy_context_cmd(phy, channel, _valid_tx, _valid_rx, id, width);
      if (!send_checked(cmd::kPhyContextCmd, phy, sizeof(phy),
                        "PHY_CONTEXT", error, _dqa)) return false;
    }
    if (_dqa) {
      // iwm_init_hw order after the PHY contexts (7000 family): TX backoff 0,
      // TEMP_REPORTING_THRESHOLDS (CT_KILL_BY_FW, capa 74), device power.
      // (No THERMAL_MNG_BACKOFF: with CT_KILL_BY_FW + TEMP_MITIGATION in the
      // ucode, iwl_mvm_up leaves thermal throttling to the firmware.)
      if (_image.capa_flags[2] & (1u << 10)) {
        // Wide command PHY_OPS_GROUP (4) / 0x04, payload iwm_temp_report_ths_cmd
        // {le32 num_temps, le16 thresholds[8]} all zero; the payload starts
        // with the rest of the wide header {le16 len, reserved, version}.
        uint8_t ths[4 + 20] = {20, 0, 0, 0};
        if (!send_wide(0x04, 0x04, ths, sizeof(ths), "TEMP_REPORT_THS", error)) return false;
      }
      uint8_t dpwr[cmd::kPowerTableBytes] = {};
      cmd::build_power_table_cmd(dpwr);
      if (!send_checked(cmd::kPowerTableCmd, dpwr, sizeof(dpwr),
                        "POWER_TABLE device", error)) return false;
    }
    // LAR firmware (AC 3168, API 29) keeps the radio off every channel until
    // it has a regulatory domain; the 3165's 7265-17 ucode has no LAR. Like
    // iwm_init_hw / iwl_mvm_init_mcc, ask for the world domain "ZZ" before
    // the binding tunes the PHY. MCC_UPDATE_CMD (0xC8): {le16 mcc ('Z'<<8|'Z'),
    // u8 source_id, u8 reserved} (v1, 4 B) or + key + 5 reserved dwords
    // (v2, 28 B) when the ucode has LAR_SUPPORT_V3 (capa 73).
    if (_image.capa_flags[0] & (1u << 1)) {
      const bool v3 = (_image.capa_flags[2] & (1u << 9)) != 0;
      const bool get_current = (_image.api_flags & (1u << 9)) ||   // API_WIFI_MCC_UPDATE
                               (_image.capa_flags[0] & (1u << 29)); // CAPA_LAR_MULTI_MCC
      uint8_t mcc[28] = {};
      // le16 mcc = alpha2[0] << 8 | alpha2[1]; the service passes the
      // learned country (--country), else the world domain.
      const bool have_cc = _country.size() == 2 &&
                           std::isupper(static_cast<unsigned char>(_country[0])) &&
                           std::isupper(static_cast<unsigned char>(_country[1]));
      mcc[0] = have_cc ? static_cast<uint8_t>(_country[1]) : 'Z';
      mcc[1] = have_cc ? static_cast<uint8_t>(_country[0]) : 'Z';
      if (have_cc) L("MCC country " + _country);
      mcc[2] = get_current ? 0x10 /* MCC_SOURCE_GET_CURRENT */ : 0x00 /* OLD_FW */;
      if (!send_checked(0xC8, mcc, v3 ? 28 : 4,
                        v3 ? "MCC_UPDATE ZZ (v2)" : "MCC_UPDATE ZZ (v1)", error)) return false;
      // The reply (channel list) is not needed; give the ucode time to apply it.
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    std::vector<uint8_t> mac(cmd::kMacContextBytes, 0);
    cmd::build_mac_context_cmd(mac.data(), address ? address : kDefaultAddr, 1, false, _mac_type);
    if (!send_checked(cmd::kMacContextCmd, mac.data(), mac.size(),
                      "MAC_CONTEXT ADD", error, _dqa)) return false;
    if (_dqa) {
      // iwl_mvm_mac_ctx_changed / monitor: SF_UNINIT before the binding.
      cmd::build_sf_cfg_cmd(sf, 2 /* IWM_SF_UNINIT */);
      if (!send_checked(cmd::kSfCfgCmd, sf, sizeof(sf), "SF_CONFIG UNINIT", error)) return false;
    }
    std::vector<uint8_t> bind(cmd::kBindingCmdBytes, 0);
    cmd::build_binding_cmd(bind.data());
    if (!send_checked(cmd::kBindingContextCmd, bind.data(), bind.size(),
                      "BINDING_CONTEXT", error, true)) return false;
    uint8_t pwr[cmd::kPowerTableBytes] = {};
    cmd::build_power_table_cmd(pwr);
    if (_dqa) {
      // Linux monitor start (iwl_mvm_start_ap_ibss-like path for MONITOR):
      // POWER_TABLE, TIME_QUOTA, then the sniffer queue and station.
      if (!send_checked(cmd::kPowerTableCmd, pwr, sizeof(pwr),
                        "POWER_TABLE", error)) return false;
      // No DYNAMIC_QUOTA (capa 44): give binding 0 the whole schedule
      // (iwm_update_quotas, TIME_QUOTA v1 = 4 x {id_and_color, quota,
      // max_duration}); without it the bound PHY gets no air time.
      uint8_t q[48];
      std::memset(q, 0, sizeof(q));
      for (int i = 1; i < 4; ++i) std::memset(q + i * 12, 0xFF, 4); // INVALID
      q[4] = 128; // IWM_MAX_QUOTA
      if (!send_checked(cmd::kTimeQuotaCmd, q, sizeof(q), "TIME_QUOTA", error)) return false;
      if (!enable_monitor_queue()) return false;
    }
    std::vector<uint8_t> sta(cmd::kAddStaCmdBytes, 0);
    cmd::build_add_sta_cmd_ex(sta.data(), sta.size(),
                              cmd::AddStaParams{2, 0, 1, 1u << regs::g_tx_queue,
                                                sta_type_api, nullptr});
    if (!send_checked(cmd::kAddSta, sta.data(),
                      sta_type_api ? sta.size() : sta.size() - 4,
                      "ADD_STA monitor", error, true)) return false;

    if (!_dqa) {
      // iwm_run() follow-up for monitor (older non-DQA path): MAC MODIFY,
      // SF full-on, device power.
      cmd::build_mac_context_cmd(mac.data(), address ? address : kDefaultAddr,
                                 2 /* MODIFY */, true, _mac_type);
      if (!send_checked(cmd::kMacContextCmd, mac.data(), mac.size(),
                        "MAC_CONTEXT MODIFY", error)) return false;
      cmd::build_sf_cfg_cmd(sf, 1 /* IWM_SF_FULL_ON */, true, 4096 /* LEGACY: non-HT node */);
      if (!send_checked(cmd::kSfCfgCmd, sf, sizeof(sf), "SF_CONFIG FULL_ON", error)) return false;
    }
    uint8_t mcast[cmd::kMcastFilterBytes] = {};
    cmd::build_mcast_filter_cmd(mcast, address ? address : kDefaultAddr);
    if (!send_checked(cmd::kMcastFilterCmd, mcast, sizeof(mcast),
                      "MCAST_FILTER", error)) return false;
    if (!_dqa && !send_checked(cmd::kPowerTableCmd, pwr, sizeof(pwr),
                               "POWER_TABLE", error)) return false;
    if (_dqa) {
      fwload::g_hold_mac_access = false;
      fwload::nic_unlock(_access);
    }
    L("monitor contexts set on channel " + std::to_string(channel));

    _channel = channel;
    _width = width;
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
      // Each packet: [len_n_flags:4][rx hdr:4][payload], 0x40-aligned.
      size_t off = 0;
      while (off + 8 <= kDmaPageBytes) {
        const uint32_t lnf = rd32le(rb + off);
        const uint32_t flen = lnf & 0x3FFF;
        if (lnf == 0 || lnf == 0xFFFFFFFFu || flen < 8 ||
            off + 4 + flen > kDmaPageBytes) break;
        const uint8_t code = rb[off + 4];
        // 7000 family (no multi-queue RX), as iwm_rx_rx_phy_cmd/iwm_rx_mpdu:
        // REPLY_RX_PHY_CMD (0xC0) carries iwm_rx_phy_info for the next MPDU;
        // REPLY_RX_MPDU_CMD (0xC1) is {le16 byte_count, le16 reserved},
        // the 802.11 frame (with FCS: MAC_FILTER_IN_CRC32), le32 rx_pkt_status.
        const uint8_t *pl = rb + off + 8;
        const size_t plen = flen - 4;
        if (code == REPLY_TX_CMD && plen >= 4 + 36 + 2) {
          // iwm_tx_resp (API v3) after the 4-byte rx header; status @36.
          const uint16_t status = rd16le(pl + 36);
          bool ok = (status & 0xFF) == 0x01 || (status & 0xFF) == 0x02;
          ++_tx_resp_total;
          // Software ACK: the ucode does not match the peer's ACK to injected
          // frames (bugzilla 196715) but hands it to us as a control frame,
          // just before this response. A fresh one turns a failure into a
          // delivery for unicast data.
          {
            const bool udata = ((rb[off + 7] & 0x1F) == kPeerQueue ? _peer_copy : _tx_copy)[rb[off + 6]]
                                   .bytes.size() >= 24;
            if (_ack_credit && std::chrono::steady_clock::now() - _ack_credit_at > std::chrono::milliseconds(3))
              _ack_credit = 0;
            if (!ok && udata && _ack_credit) {
              --_ack_credit;
              ok = true;
              ++_soft_acked;
            }
          }
          if (((rb[off + 7] & 0x1F) == kPeerQueue ? _peer_copy : _tx_copy)[rb[off + 6]].bytes.size() >= 24 &&
              _tx_resp_logged < 12) {
            ++_tx_resp_logged;
            char h[160];
            std::snprintf(h, sizeof(h),
                          "diag: tx-resp status=0x%04X frames=%u rts_fail=%u data_fail=%u rate=0x%08X ra_tid=0x%02X fc=0x%04X",
                          status, pl[0], pl[2], pl[3], rd32le(pl + 4), pl[33], rd16le(pl + 34));
            L(h);
          }
          if (ok) ++_tx_resp_ok;
          else { ++_tx_resp_fail; _tx_last_fail = status; }
          // Rate ladder: first-attempt outcome, and a give-up when every
          // retry failed (iwx radio_main). pl[3] = failure_frame (retries).
          const uint8_t ridx = rb[off + 6];
          const bool rpeer = (rb[off + 7] & 0x1F) == kPeerQueue;
          PendingTx *copies = rpeer ? _peer_copy : _tx_copy;
          bool *ucasts = rpeer ? _peer_ucast : _tx_ucast;
          _last_tx_resp = std::chrono::steady_clock::now();
          if (!ok && !copies[ridx].bytes.empty()) {
            // Software resend (as the iwx radio): the peer was likely off
            // channel; a lost frame stalls the TCP stream far longer.
            PendingTx p = std::move(copies[ridx]);
            // An AWDL peer is on our channel only in its availability
            // windows: keep resending until it is back (iwx: up to 120 sends
            // in 600 ms, awdl::resend_backoff_us).
            if (p.tries < _max_sends &&
                _last_tx_resp - p.t0 < std::chrono::microseconds(awdl::kResendWindowUS)) {
              p.bytes[1] |= 0x08; // retry
              p.not_before = _last_tx_resp + std::chrono::microseconds(awdl::resend_backoff_us(p.tries));
              ++_tx_resent;
              std::lock_guard<std::mutex> g(_txq_mutex);
              _txq.push_front(std::move(p));
            } else {
              ++_tx_gave_up;
            }
          }
          copies[ridx].bytes.clear();
          if (ucasts[ridx]) {
            ucasts[ridx] = false;
            // First-try success climbs, a failure after all retries counts
            // against the step (four in a row step down), as RateLadder.
            _ladder.note(ok && pl[3] == 0, false /* 20 MHz rates only */);
          }
        } else if (code == REPLY_RX_PHY_CMD && plen >= 60) {
          _phy_energy = static_cast<uint8_t>(rd32le(pl + 24 + 4) & 0xFF); // non_cfg_phy[1]
          _phy_rate = rd32le(pl + 56);
        } else if (code == REPLY_RX_MPDU_CMD && plen >= 4) {
          const uint16_t mpdu_len = rd16le(pl);
          if (mpdu_len >= 10 && 4u + mpdu_len + 4u <= plen) {
            const uint32_t pkt_status = rd32le(pl + 4 + mpdu_len);
            constexpr uint32_t kCrcOk = 0x01, kOverrunOk = 0x02;
            if ((pkt_status & (kCrcOk | kOverrunOk)) == (kCrcOk | kOverrunOk)) {
              // An ACK to our AWDL address (fc 0xD4, RA at 4): credit for
              // the TX response that follows it.
              if (pl[4] == 0xD4 && mpdu_len >= 10 && _have_own &&
                  std::memcmp(pl + 4 + 4, _own_addr, 6) == 0) {
                ++_ack_rx;
                if (_soft_ack) {
                  _ack_credit = _ack_credit < 4 ? _ack_credit + 1 : 4;
                  _ack_credit_at = std::chrono::steady_clock::now();
                }
              }
              MonFrame f;
              f.data = pl + 4;
              f.len = mpdu_len >= 14 ? mpdu_len - 4u : mpdu_len; // drop the FCS
              f.channel = _channel;
              f.status = static_cast<uint16_t>(pkt_status);
              f.rate_n_flags = _phy_rate;
              f.dbm = static_cast<int8_t>(_phy_energy ? -static_cast<int>(_phy_energy) : -100);
              cb(f);
              ++delivered;
            }
          }
        }
        off += (4 + static_cast<size_t>(flen) + 0x3F) & ~size_t(0x3F); // FH_RSCSR_FRAME_ALIGN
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

  // Inject one raw 802.11 frame (no radiotap, no FCS) through monitor queue 15.
  // Unicast data rate (rate_n_flags without antenna; 0 = OFDM 6M) and how
  // many times a frame is sent in all (1 = no software resend).
  // ack = false: the AC 3168 ucode never matched the iPhone's ACKs (every
  // unicast frame ended 0x83 although the peer got it), so retries only
  // burned airtime. Without ACK each frame is sent `sends` times, back to
  // back; the receiver drops the duplicates (same sequence, retry bit).
  void set_data_rate(uint32_t rate, unsigned sends, bool ack, bool qos_normal_ack = false,
                     bool peer_station = false) {
    _peer_mode = peer_station;
    _qos_normal_ack = qos_normal_ack;
    _data_rate = rate;
    _max_sends = sends ? sends : 1;
    _data_ack = ack;
  }

  // Queue a frame for TX (any thread); pump_tx() sends it.
  void queue_tx(const uint8_t *frame, size_t len) {
    if (!frame || !len) return;
    PendingTx p;
    p.bytes.assign(frame, frame + len);
    p.t0 = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> g(_txq_mutex);
    _txq.push_back(std::move(p));
  }
  size_t tx_queued() {
    std::lock_guard<std::mutex> g(_txq_mutex);
    return _txq.size();
  }
  // Send queued frames while fewer than kMaxInflight are unanswered: each
  // in-flight frame owns one of kSlotPages command pages (idx % 64), so
  // sending past that overwrote commands the firmware was still reading
  // (lost frames, 0x83, and ucode asserts under load).
  // `may_send(ra)` false holds unicast data for that receiver (the peer is
  // off our channel), for at most kMaxHoldMs after it was queued.
  unsigned tx_held() const { return _tx_held; }
  unsigned pump_tx(const std::function<bool(const uint8_t *)> &may_send = nullptr) {
    unsigned sent = 0;
    for (;;) {
      unsigned inflight = static_cast<unsigned>(_tx_count - _tx_resp_total - _tx_resp_lost);
      if (inflight >= kMaxInflight) {
        // A missing TX response must not stall TX for good.
        if (std::chrono::steady_clock::now() - _last_tx_resp < std::chrono::milliseconds(250)) break;
        _tx_resp_lost += inflight;
        _last_tx_resp = std::chrono::steady_clock::now();
      }
      PendingTx p;
      {
        std::lock_guard<std::mutex> g(_txq_mutex);
        // First frame not waiting on its resend backoff.
        const auto now = std::chrono::steady_clock::now();
        auto it = _txq.begin();
        bool held = false;
        while (it != _txq.end()) {
          if (it->not_before > now) { ++it; continue; }
          const auto &b = it->bytes;
          if (may_send && b.size() >= 24 && (b[0] & 0x0C) == 0x08 && !(b[4] & 0x01) &&
              now - it->t0 < std::chrono::milliseconds(kMaxHoldMs) && !may_send(b.data() + 4)) {
            held = true;
            ++it;
            continue;
          }
          break;
        }
        if (held) ++_tx_held;
        if (it == _txq.end()) break;
        p = std::move(*it);
        _txq.erase(it);
      }
      if (inflight == 0) _last_tx_resp = std::chrono::steady_clock::now();
      // Knob: QoS data asks for a normal ACK (QoS control ack policy 00);
      // a Block Ack policy without an agreement gets no ACK we can match.
      if (_qos_normal_ack && p.bytes.size() >= 26 && p.bytes[0] == 0x88 && !(p.bytes[4] & 1))
        p.bytes[24] &= static_cast<uint8_t>(~0x60);
      // Knob: unicast data to the peer through its own firmware station and
      // queue (Linux sends to a peer from a LINK station on that station's
      // DQA queue), so the ucode expects and matches its ACK.
      const bool to_peer = _peer_mode && !_peer_failed && p.bytes.size() >= 24 &&
                           (p.bytes[0] & 0x0C) == 0x08 && !(p.bytes[4] & 0x01) &&
                           (_peer_ready ? std::memcmp(p.bytes.data() + 4, _peer_addr, 6) == 0
                                        : add_peer(p.bytes.data() + 4));
      const uint8_t idx = static_cast<uint8_t>(to_peer ? _peer_cur : _tx_cur);
      if (!inject(p.bytes.data(), p.bytes.size(), to_peer)) continue;
      ++sent;
      const auto &f = p.bytes;
      if (f.size() >= 24 && (f[0] & 0x0C) == 0x08 && !(f[4] & 0x01)) {
        if (p.tries == 0 && _tx_data_logged < 6) {
          ++_tx_data_logged;
          std::string h = "diag: tx data len=" + std::to_string(f.size()) + ":";
          char x[4];
          for (size_t i = 0; i < f.size() && i < 40; ++i) { std::snprintf(x, sizeof(x), " %02X", f[i]); h += x; }
          L(h);
        }
        ++p.tries;
        if (!_data_ack) {
          if (p.tries < _max_sends) {
            p.bytes[1] |= 0x08; // retry: the peer drops the duplicate
            ++_tx_resent;
            std::lock_guard<std::mutex> g(_txq_mutex);
            _txq.push_front(std::move(p));
          }
        } else {
          (to_peer ? _peer_copy : _tx_copy)[idx] = std::move(p);
        }
      }
    }
    return sent;
  }

  bool inject(const uint8_t *frame, size_t len, bool to_peer = false) {
    if (!_open || !_cmd || !frame || !len) return false;
    const DmaSegment *ring_seg = seg(to_peer ? "peer-ring" : "tx-ring");
    const DmaSegment *slot_seg = seg(to_peer ? "peer-slots" : "tx-slots");
    const DmaSegment *scratch_seg = seg(to_peer ? "peer-scratch" : "tx-scratch");
    size_t &cur = to_peer ? _peer_cur : _tx_cur;
    const unsigned qid = to_peer ? kPeerQueue : regs::g_tx_queue;
    if (!ring_seg || !slot_seg || !scratch_seg ||
        !ring_seg->mapped() || !slot_seg->mapped() || !scratch_seg->mapped())
      return false;
    const uint8_t idx = static_cast<uint8_t>(cur);
    // TX inject is serial; reuse a small ring of physical pages while the
    // firmware command index / TFD slot keep the full 0..255 sequence.
    const size_t nslots = std::max<size_t>(1, slot_seg->bytes / kDmaPageBytes);
    const size_t slot_i = size_t(idx) % nslots;
    uint8_t *slot_va = slot_seg->va + slot_i * kDmaPageBytes;
    const uint64_t slot_pa = slot_i < slot_seg->phys_pages.size()
                                 ? slot_seg->phys_pages[slot_i]
                                 : slot_seg->pa + slot_i * kDmaPageBytes;
    const uint64_t scratch_pa = slot_i < scratch_seg->phys_pages.size()
                                    ? scratch_seg->phys_pages[slot_i]
                                    : scratch_seg->pa + slot_i * kDmaPageBytes;
    cmd::PreparedCmd pc;
    std::string error;
    // Unicast data follows the awdl::RateLadder (as the iwx radio does);
    // everything else goes at OFDM 6M with 3 retries.
    // The 0xEDC/0x1036 asserts came with unbounded fire-and-forget TX
    // (command pages reused while in flight, see pump_tx). Ladder kept to
    // 20 MHz rates (24M, HT MCS 4/5/7) and 3 retries; pump_tx resends.
    // At 24M nearly no unicast data was ACKed on the AC 3168, so the rate
    // is set at run time (set_data_rate, from a file the radio watches):
    // 0 = OFDM 6M, otherwise a rate_n_flags value without antenna bits.
    const bool ucast_data = len >= 24 && (frame[0] & 0x0C) == 0x08 && !(frame[4] & 0x01);
    uint32_t rate = 0;
    if (ucast_data && _data_rate == kRateLadder) rate = cmd::ladder_rate_n_flags(_ladder.step);
    else if (ucast_data && _data_rate) rate = _data_rate | cmd::tx_ant_bits();
    (to_peer ? _peer_ucast : _tx_ucast)[idx] = ucast_data;
    if (!cmd::prepare_tx(slot_va, kDmaPageBytes, ring_seg->va, ring_seg->bytes,
                         idx, frame, len, slot_pa, scratch_pa, pc, error,
                         rate, 3, !(ucast_data && !_data_ack), static_cast<int>(qid),
                         to_peer ? kPeerSta : cmd::kMonitorStaId)) {
      L("tx: prepare failed: " + error); return false;
    }
    _cmd->update_sched(qid, idx, pc.bc_ent);
    if (!fwload::nic_lock(_access)) { L("tx: nic_lock failed"); return false; }
    // DQA: CBBC for every queue was set once after ALIVE; rewriting the ring
    // base while the FH may still fetch the previous TFD can reset its read
    // index. The older non-DQA path keeps setting it here.
    if (!_dqa)
      _access.write32(regs::FH_MEM_CBBC_QUEUE(qid),
                      static_cast<uint32_t>((ring_seg->pa >> 8) & 0x0FFFFFFFu));
    _access.write32(regs::HBUS_TARG_WRPTR, pc.doorbell);
    fwload::nic_unlock(_access);
    if (++_tx_count <= 2) {
      // The first TX commands as the device sees them: TFD + command bytes.
      std::string d = "tx: frame " + std::to_string(_tx_count) + " tfd:";
      const uint8_t *t = ring_seg->va + idx * dma::kTfdBytes;
      char x[8];
      for (size_t i = 0; i < 4 + 3 * 6; ++i) { std::snprintf(x, sizeof(x), " %02X", t[i]); d += x; }
      d += " cmd:";
      for (size_t i = 0; i < 4 + 56 + 26 && i < pc.total_bytes; ++i) {
        std::snprintf(x, sizeof(x), " %02X", slot_va[i]); d += x;
      }
      char y[64];
      std::snprintf(y, sizeof(y), " total=%zu slot_pa=0x%llX", pc.total_bytes,
                    static_cast<unsigned long long>(slot_pa));
      L(d + y);
    }
    cur = (cur + 1) % kRingEntries;
    return true;
  }

  // Station kPeerSta for `a` (the iPhone's AWDL address) on DQA queue
  // kPeerQueue: ring base, write pointer, SCD_QUEUE_CFG, then ADD_STA with
  // the queue in tfd_queue_msk (iwl_mvm_add_int_sta_with_queue order on the
  // old TX API). LINK station type (0, the v7 default), mac MAC(0,0), no
  // aggregation (tid_disable_tx all). One peer per radio run.
  // shortcut: a second peer keeps using the monitor station; re-point the
  // station (REMOVE_STA + ADD_STA) if multi-peer sends ever matter.
  bool add_peer(const uint8_t a[6]) {
    if (_peer_ready || _peer_failed) return _peer_ready;
    if (!_dqa) { _peer_failed = true; return false; } // DQA queues only
    const DmaSegment *ring = seg("peer-ring");
    if (!ring || !ring->mapped() || !fwload::nic_lock(_access)) { _peer_failed = true; return false; }
    std::memset(ring->va, 0, ring->bytes);
    _access.write32(regs::FH_MEM_CBBC_QUEUE(kPeerQueue),
                    static_cast<uint32_t>((ring->pa >> 8) & 0x0FFFFFFFu));
    _access.write32(regs::HBUS_TARG_WRPTR, (kPeerQueue << 8) | 0);
    fwload::nic_unlock(_access);
    std::string error;
    uint8_t scdq[cmd::kScdQueueCfgBytes] = {};
    cmd::build_scd_queue_cfg_cmd(scdq, kPeerQueue, kPeerSta, 1 /* TX_FIFO_BE */, 0,
                                 0 /* IWL_TID_NON_QOS */, false);
    std::vector<uint8_t> sta(cmd::kAddStaCmdBytes, 0);
    cmd::AddStaParams sp;
    sp.sta_id = kPeerSta;
    sp.mac_id = 0;
    sp.station_type = 0; // IWL_STA_LINK
    sp.queue_mask = 1u << kPeerQueue;
    sp.sta_type_api = _sta_type_api;
    sp.addr = a;
    cmd::build_add_sta_cmd_ex(sta.data(), sta.size(), sp);
    if (!send_checked(cmd::kScdQueueCfg, scdq, sizeof(scdq), "SCD_QUEUE_CFG peer", error) ||
        !send_checked(cmd::kAddSta, sta.data(), _sta_type_api ? sta.size() : sta.size() - 4,
                      "ADD_STA peer", error, true)) {
      L("tx: peer station failed, staying on the monitor station: " + error);
      _peer_failed = true;
      return false;
    }
    std::memcpy(_peer_addr, a, 6);
    _peer_ready = true;
    char b[96];
    std::snprintf(b, sizeof(b), "tx: peer station %u on queue %u for %02x:%02x:%02x:%02x:%02x:%02x",
                  kPeerSta, kPeerQueue, a[0], a[1], a[2], a[3], a[4], a[5]);
    L(b);
    return true;
  }

  // awdld's AWDL address (RADIO_LINK_SET_ADDRESS): put it on the listener
  // MAC (MAC_CONTEXT MODIFY, as IwxDevice::set_address) so the firmware
  // ACKs unicast frames sent to it, and on the multicast filter.
  bool set_address(const uint8_t a[6]) {
    if (!_open || !_cmd) return false;
    std::string error;
    std::vector<uint8_t> mac(cmd::kMacContextBytes, 0);
    cmd::build_mac_context_cmd(mac.data(), a, 2 /* MODIFY */, false, _mac_type);
    if (!send_checked(cmd::kMacContextCmd, mac.data(), mac.size(),
                      "MAC_CONTEXT MODIFY (AWDL address)", error, true)) return false;
    uint8_t mcast[cmd::kMcastFilterBytes] = {};
    cmd::build_mcast_filter_cmd(mcast, a);
    send_checked(cmd::kMcastFilterCmd, mcast, sizeof(mcast), "MCAST_FILTER", error);
    char b[64];
    std::memcpy(_own_addr, a, 6);
    _have_own = true;
    std::snprintf(b, sizeof(b), "address %02x:%02x:%02x:%02x:%02x:%02x on the listener MAC",
                  a[0], a[1], a[2], a[3], a[4], a[5]);
    L(b);
    return true;
  }

  // Called from the RX loop: once the ucode asserts (SW_ERR/HW_ERR), log
  // its error table a single time so a TX-path crash names itself.
  bool check_fw_error() {
    if (_fw_error_logged || !_open) return _fw_error_logged;
    const uint32_t csr_int = _access.read32(regs::CSR_INT);
    if (csr_int == 0xFFFFFFFFu ||
        (csr_int & (regs::CSR_INT_BIT_SW_ERR | regs::CSR_INT_BIT_HW_ERR))) {
      _fw_error_logged = true;
      char b[96];
      std::snprintf(b, sizeof(b), "firmware error while running (CSR_INT=0x%08X, tx injected %zu)",
                    csr_int, _tx_count);
      L(b);
      dump_fw_error();
    }
    return _fw_error_logged;
  }
  // Diagnostic summary of the RX ring: status word + per-code packet counts.
  std::string rx_stats() const {
    if (!_rx.status || !_rx.buffers) return "rx: no ring";
    const uint8_t *st = _rx.status->va;
    char b[96];
    std::snprintf(b, sizeof(b), "closed=%u finished=%u",
                  rd16le(st), rd16le(st + 4));
    std::string s = std::string("rx-status ") + b;
    {
      char t[256];
      std::snprintf(t, sizeof(t), " tx-resp=%u ok=%u fail=%u last_fail=0x%04X resent=%u gave_up=%u lost=%u rate=0x%X sends=%u ack=%d ack-rx=%u soft-acked=%u",
                    _tx_resp_total, _tx_resp_ok, _tx_resp_fail, _tx_last_fail, _tx_resent, _tx_gave_up,
                    _tx_resp_lost, _data_rate, _max_sends, _data_ack ? 1 : 0, _ack_rx, _soft_acked);
      s += t;
    }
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
    // Always quiesce the firmware, even if open() failed partway through:
    // leaving the uCode running while the daemon exits makes the vendor
    // driver fail to start on restore (Windows Code 10). stop_device is
    // idempotent and safe on a partially-initialised card.
    if (_access.is_open()) {
      fwload::BringUpLog stop_log;
      fwload::stop_device(_access, stop_log);
      for (const auto &line : stop_log.lines) L(line);
    }
    _open = false;
    _cmd.reset();
    // ProxyHwAccess::arm_close_ops registered a process-exit hook that tears
    // down the DMA close operations; no explicit close API exists here.
  }

 private:
  static constexpr size_t kBcTableBytes = 31 * 640;
  // Commands and TX inject are strictly serial (each send waits for its reply
  // before the next), so only one slot is live at a time. AWE pages below 4 GiB
  // are scarce on the 3165 (~200-550), so reuse a small ring of physical pages
  // instead of reserving 256 pages per queue. The firmware command index / TFD
  // index still use the full 0..255 sequence; only the physical page is reused.
  static constexpr size_t kSlotPages = 64; // > any fire-and-forget backlog
  // The sub-4 GiB pool on the 3165 is heavily fragmented (measured: 698 pages
  // but longest contiguous run = 6, zero 8-page runs). The TFD rings must be
  // physically contiguous (the FH engine walks CBBC base + idx), so an 8-page
  // ring cannot be placed at all. One page holds 32 TFDs and needs only a
  // single free page -- always available. 32 in-flight commands/TX frames is
  // ample for a serial monitor client.
  // The FH/SCD index a TFD ring modulo 256 (TFD_QUEUE_SIZE_MAX). A shorter
  // ring wrapped our write pointer at 32 while the hardware went on fetching
  // TFDs 32..255 from past the end of the ring.
  static constexpr size_t kRingEntries = 256;
  static constexpr uint8_t REPLY_RX_MPDU_CMD = 0xC1;
  static constexpr uint8_t REPLY_RX_PHY_CMD = 0xC0;
  static constexpr uint8_t REPLY_TX_CMD = 0x1C;
  unsigned _tx_resp_total = 0, _tx_resp_ok = 0, _tx_resp_fail = 0;
  uint16_t _tx_last_fail = 0;
  uint8_t _phy_energy = 0;  // last iwm_rx_phy_info energy_a (-dBm)
  uint32_t _phy_rate = 0;   // last iwm_rx_phy_info rate_n_flags
  static constexpr size_t kMpduDescBytes = 48; // iwm_rx_mpdu_desc incl. v1
  static const uint8_t kDefaultAddr[6];

  void L(const std::string &s) const { if (_log) _log("session: " + s); }

  // Send a host command. `want_resp` must match the firmware command's flags:
  // itlwm sends most configuration commands (TX_ANT/BT_CONFIG/SF/PHY_CONFIG/
  // PHY_CONTEXT/MAC_CONTEXT/BINDING/...) with flags=0 -- they do NOT generate
  // a reply. Only status-bearing commands (ADD_STA, SCD_QUEUE_CFG) use
  // IWM_CMD_WANT_RESP. Waiting for a reply on a fire-and-forget command times
  // out (the 3165 REGULAR PHY_CONFIG failure); matching an unrelated packet
  // by idx is also unsafe.
  bool send_checked(uint8_t code, const uint8_t *payload, size_t len,
                    const char *name, std::string &error,
                    bool want_resp = false, bool quiet = false, uint8_t group = 0) {
    if (_recycle_rx) recycle_rx();
    // group != 0: wide command (the payload carries {len, reserved, version}).
    const uint32_t status = _cmd->send(code, group, payload, len, want_resp,
                                       *_rx.buffers, _rx.rb_count, error);
    // A fire-and-forget command gets no reply, so a ucode assert it causes
    // would only show up later. Check the SW_ERR/HW_ERR causes after every
    // command and name the command that killed the firmware.
    if (!want_resp) sleep_us_ms(5);
    const uint32_t csr_int = _access.read32(regs::CSR_INT);
    if (csr_int & (regs::CSR_INT_BIT_SW_ERR | regs::CSR_INT_BIT_HW_ERR)) {
      char b[96];
      std::snprintf(b, sizeof(b), " -> firmware error after this command (CSR_INT=0x%08X)", csr_int);
      L(std::string(name) + b);
      dump_fw_error();
      error = std::string("firmware error after ") + name;
      return false;
    }
    if (status == 0xFFFFFFFFu || status == 0xFFFFFFFEu || status > 1u) {
      char b[16];
      std::snprintf(b, sizeof(b), "0x%08X", status);
      L(std::string(name) + " FAILED status=" + b + ": " + error);
      dump_fw_error();
      return false;
    }
    if (!quiet) L(std::string(name) + (want_resp ? " ok (reply)" : " sent"));
    return true;
  }

  bool send_wide(uint8_t opcode, uint8_t group, const uint8_t *payload, size_t len,
                 const char *name, std::string &error) {
    return send_checked(opcode, payload, len, name, error, false, false, group);
  }

  size_t rx_backlog() const {
    if (!_rx.status) return 0;
    const size_t mask = _rx.rb_count - 1;
    return (((rd16le(_rx.status->va) & 0x0FFF) & mask) - _rb_cur) & mask;
  }

  // Every packet in the RX buffers. Packets are packed into an RB at
  // FH_RSCSR_FRAME_ALIGN (0x40) steps: [len_n_flags:4][code][flags][idx][qid]
  // [payload]; len_n_flags counts the 4-byte header, not itself.
  template <class Fn> void for_each_rx_packet(Fn fn) const {
    if (!_rx.buffers || !_rx.buffers->va) return;
    for (size_t b = 0; b < _rx.rb_count; ++b) {
      const uint8_t *rb = _rx.buffers->va + b * kDmaPageBytes;
      size_t off = 0;
      while (off + 8 <= kDmaPageBytes) {
        const uint32_t lnf = rd32le(rb + off);
        if (lnf == 0 || lnf == 0xFFFFFFFFu || lnf == 0x55550000u) break;
        const uint32_t flen = lnf & 0x3FFFu;
        if (flen < 4 || off + 4 + flen > kDmaPageBytes) break;
        fn(rb[off + 4], rb + off + 8, static_cast<size_t>(flen - 4));
        off += (4 + static_cast<size_t>(flen) + 0x3F) & ~static_cast<size_t>(0x3F);
      }
    }
  }

  // iwm_phy_db_set_section: keep CFG (1) and CALIB_NCH (2) once, and the
  // per-channel-group CALIB_CHG_PAPD (4) / CALIB_CHG_TXP (5) by group id.
  void collect_phy_db() {
    static constexpr uint8_t kCalibResNotifPhyDb = 0x6B;
    _phy_db.clear();
    bool complete = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2500);
    do {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      complete = false;
      for_each_rx_packet([&](uint8_t code, const uint8_t *, size_t) {
        if (code == cmd::kInitCompleteNotif) complete = true;
      });
    } while (!complete && std::chrono::steady_clock::now() < deadline);
    unsigned papd = 0, txp = 0, other = 0;
    for_each_rx_packet([&](uint8_t code, const uint8_t *p, size_t len) {
      if (code != kCalibResNotifPhyDb || len < 4) return;
      const uint16_t type = rd16le(p);
      const uint16_t size = rd16le(p + 2);
      if (4u + size > len) return;
      std::vector<uint8_t> data(p + 4, p + 4 + size);
      uint32_t key = uint32_t(type) << 16;
      if ((type == 4 || type == 5) && size >= 2) key |= rd16le(p + 4);
      else if (type != 1 && type != 2) { ++other; return; }
      _phy_db[key] = std::move(data);
    });
    for (const auto &kv : _phy_db) {
      if ((kv.first >> 16) == 4) ++papd;
      if ((kv.first >> 16) == 5) ++txp;
    }
    char b[160];
    std::snprintf(b, sizeof(b),
                  "phy-db: INIT_COMPLETE %s, %u sections (cfg %s, nch %s, papd %u, txp %u, other %u)",
                  complete ? "seen" : "NOT seen", static_cast<unsigned>(_phy_db.size()),
                  _phy_db.count(1u << 16) ? "yes" : "no", _phy_db.count(2u << 16) ? "yes" : "no",
                  papd, txp, other);
    L(b);
  }

  // iwm_send_phy_db_data: CFG, CALIB_NCH, then every PAPD and TXP group,
  // each as PHY_DB_CMD {le16 type, le16 length, data}. std::map order is
  // exactly that (type in the key's high half).
  bool send_phy_db(std::string &error) {
    static constexpr uint8_t kPhyDbCmd = 0x6C;
    if (_phy_db.empty()) {
      L("phy-db: WARNING nothing collected from INIT; PHY contexts may fail");
      return true;
    }
    unsigned sent = 0;
    for (const auto &kv : _phy_db) {
      const uint16_t type = static_cast<uint16_t>(kv.first >> 16);
      const auto &d = kv.second;
      if (4 + d.size() > cmd::kMaxPayload) {
        L("phy-db: section type " + std::to_string(type) + " too large (" +
          std::to_string(d.size()) + " B), skipped");
        continue;
      }
      std::vector<uint8_t> p(4 + d.size());
      p[0] = static_cast<uint8_t>(type);
      p[1] = static_cast<uint8_t>(type >> 8);
      p[2] = static_cast<uint8_t>(d.size());
      p[3] = static_cast<uint8_t>(d.size() >> 8);
      if (!d.empty()) std::memcpy(p.data() + 4, d.data(), d.size());
      if (!send_checked(kPhyDbCmd, p.data(), p.size(), "PHY_DB", error, false, true))
        return false;
      ++sent;
    }
    L("phy-db: sent " + std::to_string(sent) + " section(s) to the REGULAR ucode");
    return true;
  }

  static void sleep_us_ms(unsigned ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
  }
  void dump_fw_error() {
    char b[64];
    std::snprintf(b, sizeof(b), "fw state: CSR_INT=0x%08X GP_CNTRL=0x%08X",
                  _access.read32(regs::CSR_INT), _access.read32(regs::CSR_GP_CNTRL));
    L(b);
    fwload::BringUpLog dl;
    fwload::dump_error_table(_access, _err_table, dl);
    for (const auto &line : dl.lines) L(line);
    if (_rx.status && _rx.status->va) {
      std::string s = "rx: closed_rb=" + std::to_string(rd16le(_rx.status->va) & 0x0FFF) +
                      " cursor=" + std::to_string(_rb_cur) + " packets:";
      unsigned n = 0;
      for_each_rx_packet([&](uint8_t code, const uint8_t *, size_t len) {
        if (n++ < 48) {
          char b[24];
          std::snprintf(b, sizeof(b), " %02X/%u", code, static_cast<unsigned>(len));
          s += b;
        }
      });
      L(s + " (total " + std::to_string(n) + ")");
    }
  }

  void build_layout() {
    _layout.segments.clear();
    const size_t kRxRb = kRxRingEntries;
    // Firmware chunks are <=4095 B and always DMA'd from the scratch base, so
    // a single page suffices; no contiguity requirement. Only sched (SCD
    // base+offset) and cmd-ring (TFD indexed by base+idx) need contiguous runs.
    _layout.segments.push_back({"fw-scratch", kDmaPageBytes, 1, 1});
    _layout.segments.push_back({"kw", kDmaPageBytes, 1, 1}); // FH keep-warm page
    _layout.segments.push_back({"rx-rbd", kRxRb * kRxRbdBytes,
                                dma::detail::pages_for(kRxRb * kRxRbdBytes), 1});
    _layout.segments.push_back({"rx-status", kDmaPageBytes, 1, 1});
    _layout.segments.push_back({"rx-buffers", kRxRb * kRxBufferBytes, kRxRb, 1});
    const size_t sched_pages = dma::detail::pages_for(kBcTableBytes);
    _layout.segments.push_back({"sched", sched_pages * kDmaPageBytes,
                                sched_pages, sched_pages});
    const size_t ring_pages = dma::detail::pages_for(kRingEntries * kTfdBytes);
    _layout.segments.push_back({"cmd-ring", kRingEntries * kTfdBytes,
                                ring_pages, ring_pages});
    _layout.segments.push_back({"cmd-slots", kSlotPages * kDmaPageBytes,
                                kSlotPages, 1});
    // Monitor injection queue 15: single-page TFD ring (contiguous), plus
    // small reusable command/scratch page rings (see kSlotPages).
    _layout.segments.push_back({"tx-ring", kRingEntries * kTfdBytes,
                                ring_pages, ring_pages});
    _layout.segments.push_back({"tx-slots", kSlotPages * kDmaPageBytes,
                                kSlotPages, 1});
    _layout.segments.push_back({"tx-scratch", kSlotPages * kDmaPageBytes,
                                kSlotPages, 1});
    // Peer queue (kPeerQueue, station kPeerSta): its own TFD ring and pages.
    _layout.segments.push_back({"peer-ring", kRingEntries * kTfdBytes,
                                ring_pages, ring_pages});
    _layout.segments.push_back({"peer-slots", kSlotPages * kDmaPageBytes,
                                kSlotPages, 1});
    _layout.segments.push_back({"peer-scratch", kSlotPages * kDmaPageBytes,
                                kSlotPages, 1});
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
  // Clear every RB the ucode has closed since the last call and publish the
  // new write pointer (itlwm: (closed - 1) rounded down to a multiple of 8).
  void recycle_rx() {
    if (!_rx.status || !_rx.buffers || !_rx.buffers->va) return;
    const size_t mask = _rx.rb_count - 1;
    const size_t closed = (rd16le(_rx.status->va) & 0x0FFF) & mask;
    size_t guard = 0;
    while (_rb_cur != closed && guard++ < _rx.rb_count) {
      std::memset(_rx.buffers->va + _rb_cur * kDmaPageBytes, 0, kDmaPageBytes);
      _rb_cur = (_rb_cur + 1) & mask;
    }
    if (guard) {
      const uint32_t wptr = static_cast<uint32_t>(((closed == 0) ? mask : closed - 1) & ~size_t(7));
      _access.write32(regs::FH_RSCSR_CHNL0_RBDCB_WPTR_REG, wptr);
    }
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
  uint64_t _kw_pa = 0; // FH keep-warm page (FH_KW_MEM_ADDR_REG)
  uint32_t _err_table = 0; // REGULAR ucode error_event_table_ptr
  bool _dqa = false; // DQA queue plan (AC 3168)
  uint32_t _mac_type = 2; // IWM_FW_MAC_TYPE_LISTENER
  bool _recycle_rx = false; // REGULAR bring-up: return RBs before each command
  uint8_t _valid_tx = 0x3, _valid_rx = 0x3; // from PHY_SKU (1x1 on the AC 3168)
  std::map<uint32_t, std::vector<uint8_t>> _phy_db; // (type << 16 | group) -> data
  fwload::RxAliveRing _rx;
  std::unique_ptr<cmd::CommandChannel> _cmd;
  std::unordered_set<uint64_t> _seen;
  size_t _rb_cur = 0; // next RX buffer to process (uCode write cursor chase)
  size_t _tx_cur = 0; // next monitor injection slot
  size_t _tx_count = 0;
  std::string _country;
  awdl::RateLadder _ladder;
  struct PendingTx {
    std::vector<uint8_t> bytes;
    std::chrono::steady_clock::time_point t0;
    unsigned tries = 0;
    std::chrono::steady_clock::time_point not_before{};
  };
  static constexpr unsigned kMaxInflight = 48; // < kSlotPages
  static constexpr int kMaxHoldMs = 450;       // awdl_sched::kPeerPauseCeilingUS
  unsigned _tx_held = 0;
  uint8_t _own_addr[6] = {};
  bool _have_own = false, _soft_ack = true;
  unsigned _ack_rx = 0, _soft_acked = 0, _ack_credit = 0;
  std::chrono::steady_clock::time_point _ack_credit_at{};
  unsigned _max_sends = awdl::kResendMaxAttempts;
public:
  static constexpr uint32_t kRateLadder = 0xFFFFFFFFu; // set_data_rate: follow awdl::RateLadder
private:
  uint32_t _data_rate = kRateLadder;
  bool _data_ack = true;
  bool _qos_normal_ack = false;
  static constexpr unsigned kPeerQueue = 10; // first DQA data queue
  static constexpr uint8_t kPeerSta = 3;
  bool _peer_mode = false, _peer_ready = false, _peer_failed = false;
  bool _sta_type_api = false;
  uint8_t _peer_addr[6] = {};
  size_t _peer_cur = 0;
  PendingTx _peer_copy[256];
  bool _peer_ucast[256] = {};
  unsigned _tx_resp_logged = 0, _tx_data_logged = 0;
  std::mutex _txq_mutex;
  std::deque<PendingTx> _txq;
  PendingTx _tx_copy[256];
  std::chrono::steady_clock::time_point _last_tx_resp{};
  unsigned _tx_resent = 0, _tx_gave_up = 0, _tx_resp_lost = 0;
  bool _tx_ucast[256] = {};
  unsigned _width = 20;
  bool _fw_error_logged = false;
  uint8_t _channel = 0;
  bool _open = false;
};

inline const uint8_t IwmRadioSession::kDefaultAddr[6] = {0x02, 0, 0, 0, 0, 1};

} // namespace iwm
