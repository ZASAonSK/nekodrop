// SPDX-License-Identifier: GPL-2.0-only
/* Radio daemon scaffold for Intel 7000-series cards (first target: 3165).
 *
 * It speaks the same winawdl radio pipe as iwxradio, but IwmDevice is a
 * scaffold: without --scaffold, open() refuses to start instead of pretending
 * to drive a card. With --scaffold the pipe, launch grammar and service wiring
 * can be exercised on a build machine with no hardware.
 */
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "iwm_device.h"
#include "pipe_server.h"
#include "radio_link.h"

namespace {

std::atomic<bool> g_stop{false};

void log_line(const std::string &s) { std::fprintf(stderr, "[iwm-radio] %s\n", s.c_str()); }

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
    } else if (std::strcmp(a, "--verbose") == 0) {
      o.verbose = true;
    } else {
      return false; // never accept a flag the backend does not implement
    }
  }
  return true;
}

} // namespace

int main(int argc, char **argv) {
  Options opt;
  if (!parse_options(argc, argv, opt)) {
    std::fprintf(stderr,
                 "usage: %s <channel> [--width 20|40|80] [--country XX] "
                 "[--firmware DIR] [--scaffold] [--hw-skeleton] [--verbose]\n"
                 "  --scaffold runs the pipe without hardware (tests only)\n"
                 "  --hw-skeleton runs the CSR alive/ready + DMA plan on a memory mirror\n",
                 argv[0]);
    return 2;
  }
  SetConsoleCtrlHandler(on_console, TRUE);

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

  std::thread stdin_thread([&] {
    char line[128];
    while (!stopping() && std::fgets(line, sizeof(line), stdin)) {
      if (std::strncmp(line, "quit", 4) == 0) {
        g_stop = true;
        break;
      }
    }
  });

  std::thread device_thread([&] {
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
    device_thread.join();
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
        TxRate rate{};
        dev.transmit(payload.data() + at, payload.size() - at, rate);
        break;
      }
      case RADIO_LINK_SET_CHANNEL:
        if (payload.size() >= 1) dev.set_channel(payload[0], opt.width);
        break;
      case RADIO_LINK_SET_ADDRESS:
        if (payload.size() >= 6) dev.set_address(payload.data());
        break;
      default:
        break;
      }
    }
    pipe.drop_client();
  }

  g_stop = true;
  device_thread.join();
  stdin_thread.detach();
  return 0;
}
