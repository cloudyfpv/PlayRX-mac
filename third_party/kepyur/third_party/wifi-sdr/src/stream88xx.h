// SPDX-License-Identifier: GPL-2.0-only
// Continuous LA streaming from the 8822B: stream8822b.S on the embedded CPU ships each completed
// 64 KiB ring bank (8192 samples) as four C2H data packets + one trailer; this side reassembles the
// banks in order and checks them. Rates are 80 MHz >> rate_sel; over USB 2 (~44 MB/s measured C2H)
// rate_sel 5 (2.5 MS/s, 20 MB/s) is the comfortable setting and 4 (5 MS/s, 40 MB/s) the ceiling.
//
// Integrity checks per bank:
//   framing   every packet is the expected C2H descriptor + length, in order; trailer seq matches
//   timing    the CPU's own stamps: shipping must end before the ADC re-enters the bank
//   staleness live data: the descriptors and the last-sample sentinel the CPU wrote last revolution
//             must have been overwritten by the ADC (if not, that part of the bank is old data);
//             synthetic data: exact pattern match outside those windows
#pragma once

#include <libusb.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "la88xx.h"
#include "session.h"

namespace wsdr {

struct StreamCfg {
  LaRingCfg la;            // la.rate_sel picks the rate (80 MHz >> rate_sel; LaRingCfg default 2)
  bool synthetic = false;  // host-filled banks, LA left stopped: transport/framing self-test
  int depth = 32;          // bulk-IN transfers kept queued
  int guard_us = 20;       // ship a bank this long after the ADC is due to finish it (< 0: test only)
  bool gapped = false;     // capture one bank, stop, ship, re-arm (banks not contiguous)
  unsigned pkt_timeout_ms = 200;
  // Play League (from upstream b212d7a / 6b70d22): 8822B, continuous, la.igi >= 0: the stream follows this IGI while
  // it runs, no restart (upstream FINDINGS "Gain changes while streaming"). Stream8822c ignores it. gain_retries:
  // counts EP0 transfers of it the chip refused and that went again with the next bank.
  const std::atomic<int> *live_igi = nullptr;
  std::atomic<uint32_t> *gain_retries = nullptr;
  // fpvDROID: the onboard program switches the RX DMA enables off and on when the C2H engine has not taken a
  // request after this many us, which frees a wedged one (SEND in stream8822b.S; unwedge() in stream88xx.cpp). The
  // engine takes a 16 KiB packet in 38..49 us on USB 3 and in ~350 us on USB 2, where it never wedges: for USB 3
  // only. 0: the program waits for ever, as upstream. on_unwedge: called on the stream thread for each such pulse.
  unsigned unwedge_us = 0;
  std::function<void()> on_unwedge;
  // fpvDROID: the onboard program does not ship a bank it would start too late to go out whole before the ADC comes
  // back to it, and the next one goes on time (counted in StreamStats::skipped and as dropped banks, not as a burst,
  // and the burst count starts afresh after it).
  bool skip_late = true;
  // fpvDROID: called on the stream thread each time run() drops a bank instead of handing it to on_bank (late or
  // overrun), as it happens: StreamStats only comes back when the run ends, and a run that keeps dropping an
  // occasional bank never does. at_start: one of the first banks of the run (start_late_skips), else mid_drops.
  std::function<void(bool at_start)> on_drop;
};

struct BankInfo {
  uint32_t seq = 0;
  int bank = 0;            // 0 / 1 (seq & 1)
  double late_us = 0;      // shipping start - bank due time
  double ship_us = 0;      // data packets, start to end
  double end_us = 0;       // end - due time; must stay below period - guard
  bool stale = false;      // live: a stale descriptor survived (bank not rewritten by the ADC)
  bool pattern_bad = false; // synthetic: payload differs from the fill pattern
};

struct StreamStats {
  uint64_t banks = 0;
  unsigned strays = 0;     // non-C2H packets skipped (MAC RX frames); fpvDROID: and what has no length of the stream's
  unsigned stale = 0;
  unsigned pattern_bad = 0;
  unsigned start_retries = 0; // starts repeated because the first packet never came (issue #2)
  unsigned start_late_skips = 0; // AnalogRX: late banks dropped at the start of a run (behind a USB hub)
  unsigned mid_drops = 0;        // Play League: banks dropped mid-run (shipped late / overrun) instead of a restart
  unsigned parts_off = 0;        // Play RX: banks whose parts' stamps were no times of the bank
  double late_max_us = 0, ship_max_us = 0, end_max_us = 0;
  double wall_s = 0;
  std::string error;       // empty unless the stream stopped on a fault
  bool lost = false;       // fpvDROID: after the fault the chip did not answer for kLinkBack: the adapter is lost
  bool port_reset = false; // fpvDROID: the host had reset the adapter's USB port under the run (Session::relink)
  bool wedged = false;     // fpvDROID: the fault was the C2H wedge; run() has pulsed the RX DMA, so one new start
                           // may bring the stream back, and if not, opening the adapter again does
  unsigned rx_pulses = 0;  // fpvDROID: RX DMA pulses the onboard program gave to free a stuck request (unwedge_us)
  unsigned mended = 0;     // fpvDROID: packets that came with their start twice after such a pulse, put right
  unsigned cut = 0;        // fpvDROID: packets that came short of their end (their bank is dropped, the run goes on)
  unsigned skipped = 0;    // fpvDROID: banks the onboard program did not ship, being too late for them (skip_late)
};

// fpvDROID: what the onboard program writes behind the trailer's prefix (stream8822b.S, "Trailer payload"). Times
// are 5 x REG 0x568, fifths of a us; counts are since the run started.
struct TrailerStamps {
  uint32_t seq;       // the bank's number in the run
  uint32_t target5;   // when the bank was due
  uint32_t start5;    // when its first data packet started
  uint32_t end5;      // when its last one had gone
  uint32_t pulses;    // RX DMA pulses given (StreamCfg::unwedge_us)
  uint32_t taken5[4]; // when each data packet had been taken: taken5[k] is when packet k + 1 starts (the last
                      // one is not read by the stream)
  uint32_t skipped;   // banks skipped (StreamCfg::skip_late)
};
static_assert(sizeof(TrailerStamps) == 40, "the onboard program writes ten words");

class Stream8822b {
public:
  static constexpr size_t kBankBytes = 0x10000;
  static constexpr size_t kBankSamples = kBankBytes / 8;
  static constexpr size_t kPrefix = 128;
  static constexpr size_t kChunk = 16352;
  // fpvDROID: + the pulse count, when each data packet was taken and the banks skipped (was kPrefix + 16)
  static constexpr size_t kTrailerPayload = kPrefix + sizeof(TrailerStamps);

  Stream8822b(Session &s, const StreamCfg &c) : _s(s), _c(c) {}
  double fs() const { return 80e6 / (1u << _c.la.rate_sel); }
  double period_us() const { return kBankSamples / fs() * 1e6; }
  // Streams until on_bank returns false, stop is set, or a fault. bank points at kBankBytes bytes
  // (kBankSamples little-endian u64 LA words). Restores every register it touched.
  StreamStats run(const std::function<bool(const uint8_t *bank, const BankInfo &)> &on_bank,
                  const std::atomic<bool> *stop = nullptr);

private:
  Session &_s;
  StreamCfg _c;
};

// 8822B LA dma_type with both RX paths in one word: path A I/Q [11:0]/[23:12], path B [35:24]/[47:36],
// post-DFIR at every rate; B leads A by ~146 ns (FINDINGS "8822B dual-path tap"). dma_type 0 is A alone.
constexpr int kDmaBothPaths8822b = 4;

// LA word -> 12-bit I / Q (path A layout, dma_type 0/1).
inline int la_i(uint64_t w) { return static_cast<int>(static_cast<int32_t>(static_cast<uint32_t>(w & 0xFFF) << 20) >> 20); }
inline int la_q(uint64_t w) { return static_cast<int>(static_cast<int32_t>(static_cast<uint32_t>((w >> 12) & 0xFFF) << 20) >> 20); }

} // namespace wsdr
