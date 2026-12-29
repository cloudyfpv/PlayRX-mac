// SPDX-License-Identifier: GPL-2.0-only
#include "stream88xx.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <optional>
#include <string>
#include <stdexcept>
#include <thread>

#include "bulkin88xx.h"
#include "c2h88xx.h"
#include "cpu88xx.h"
#include "stream8822b.h"

namespace wsdr {

namespace {
using clk = std::chrono::steady_clock;

constexpr uint32_t kStateOff = 0x1000;  // DMEM offset of the program's state block
constexpr uint32_t kRecOff = 0x1100;    // bank records (0x40 apart)
constexpr uint32_t kMagic = 0x57535431u;
constexpr uint32_t kTrailerOcp = 0x18701000u; // RX SRAM; C2H address 0x1000
// Play League live gain (upstream b212d7a): byte i = i, in the trailer's page past the trailer. start() leaves the
// packet-buffer debug window on this page, so register kIgiTabReg + v reads v while the stream runs.
constexpr uint32_t kIgiTabOcp = kTrailerOcp + 0x800;
constexpr uint16_t kIgiTabReg = 0x8800;
constexpr uint32_t kBankCpu[2] = {0xB87A0000u, 0xB87B0000u};
constexpr uint32_t kBankC2h[2] = {0x16000u, 0x06000u}; // TXFF 0x20000 / 0x30000 aliases
constexpr uint8_t kSentinel[8] = {0xE1, 0xF1, 0x47, 0x5E, 0xA5, 0xA5, 0xA5, 0xA5}; // stream8822b.S

constexpr unsigned kStartRetries = 2;
constexpr uint32_t kStartGraceBanks = 4; // AnalogRX: late banks tolerated (dropped) at the start of a run
// Play RX (wifi-sdr-0013, after snokvist/wifi-sdr f4baead): mid-run a bank is dropped, not the run ended, as long as
// no more than a kDropShare-th of the banks of the last kDropWindowS (64 banks at least) are then dropped
constexpr uint32_t kDropShare = 4;
constexpr double kDropWindowS = 0.5;

// fpvDROID: the slack in a bank's deadlines (adc_back5 in run()), in fifths of a us. kPartMargin5: for a packet taken
// unevenly. kBankSend5: how long a whole bank takes to go out at USB 3, part 0's start to the trailer (a Pixel 8 Pro
// at 40 MS/s: 168..181 us for 90 % of banks, median 173).
constexpr int32_t kPartMargin5 = 100; // 20 us
constexpr int32_t kBankSend5 = 825;   // 165 us

size_t chunk_off(int k) { return Stream8822b::kPrefix + static_cast<size_t>(k) * Stream8822b::kChunk; }

void desc(uint8_t *d, size_t payload) {
  std::memset(d, 0, 24);
  d[0] = static_cast<uint8_t>(payload & 0xFF);
  d[1] = static_cast<uint8_t>((payload >> 8) & 0x3F);
  d[3] = 0x80;  // OWN
  d[11] = 0x10; // C2H
}

std::string hex12(const uint8_t *p) {
  char b[40];
  for (int i = 0; i < 12; i++)
    std::snprintf(b + 3 * i, 4, "%02x%s", p[i], i < 11 ? "." : "");
  return b;
}

uint8_t fill(int bank, size_t i) { // synthetic pattern
  uint32_t x = static_cast<uint32_t>(i) * 0x9E3779B1u ^ (bank ? 0x5bd1e995u : 0x1b873593u);
  x ^= x >> 15;
  x *= 0x2c1b3c6du;
  return static_cast<uint8_t>(x >> 24);
}

// Where the CPU program got to, for a missed first packet: its DMEM state block (magic, seq, state,
// t_arm), the chip clock, the C2H trigger and the LA engine. fpvDROID: and the RX DMA registers the C2H wedge
// is known by (notes/c2h-wedge-handoff.md: r288 BIT7 overflow, r280 / r10c / r284 / r290 as left).
std::string chip_state(Reg &r, Cpu8822b &cpu) {
  try {
    const uint32_t now = r.r32(0x0568);
    uint32_t s[5];
    cpu.dmem_read(kStateOff, s, sizeof s);
    char b[320];
    std::snprintf(b, sizeof b,
                  "; magic %08x seq %u state %u t_arm %u now %u r294 %08x r7c0 %08x r288 %08x r284 %08x r280 %08x "
                  "r10c %08x r290 %08x",
                  s[0], s[1], s[2], s[4], now, r.r32(0x0294), r.r32(0x07C0), r.r32(0x0288), r.r32(0x0284),
                  r.r32(0x0280), r.r32(0x010C), r.r32(0x0290));
    return b;
  } catch (const std::exception &e) {
    return std::string("; state unreadable: ") + e.what();
  }
}

// fpvDROID: the C2H engine has wedged (FINDINGS §4, notes/c2h-wedge-handoff.md, signature (a)): no packet has come
// for a whole timeout, yet the request last written to 0x294 is still pending (BIT16). A working engine takes a
// request in ~40 us; this one never will. It depends on the USB 3 host: never on most, every few seconds on one AMD
// xHCI controller, every few seconds to minutes on a Pixel 8 Pro. A new start alone does not bring it back; unwedge()
// below does. Read twice, apart.
bool c2h_wedged(Reg &r) {
  try {
    if (!(r.r32(0x0294) & 0x10000u))
      return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    return (r.r32(0x0294) & 0x10000u) != 0;
  } catch (...) {
    return false; // the chip does not answer: not this (an unplug, which the Receiver reports as Lost)
  }
}

// fpvDROID: what frees a wedged engine without opening the adapter again: the RX DMA enables in REG_CR
// (HCI_RXDMA_EN and RXDMA_EN, 0x100 bits 1 and 3) off and on. MEASURED on a Pixel 8 Pro at 20 MS/s, 93 wedges, each
// given one of nine candidates in turn and then a new start: this one brought the stream back 13 times of 13, and
// REG_CR = 0 and back 13 of 13; a new start alone, 0x294 = 0, RW_RELEASE_EN, RXPKT_RELEASE_POLL, the RXDMA mode and
// aggregation off and on, SET_INTERFACE and a USB port reset, 0 of 13 or 14 each. A wedged chip reads RXDMA_REQ
// (0x284 BIT19) clear where a streaming one has it set; the pulse sets it again. The onboard program gives the same
// pulse by itself, within the bank (StreamCfg::unwedge_us); this one is for a wedge that got past it.
void unwedge(Reg &r) {
  const uint16_t cr = r.r16(0x0100);
  r.w16(0x0100, static_cast<uint16_t>(cr & ~0x000Au));
  std::this_thread::sleep_for(std::chrono::milliseconds(2));
  r.w16(0x0100, cr);
}

} // namespace

StreamStats Stream8822b::run(const std::function<bool(const uint8_t *, const BankInfo &)> &on_bank,
                             const std::atomic<bool> *stop) {
  StreamStats st;
  if (_c.gapped && _c.synthetic) {
    st.error = "gapped mode needs live data";
    return st;
  }
  Reg &r = _s.reg();
  std::optional<C2hRxPath> rx; // its constructor reads registers: built inside the try (unplug -> error)
  La8822b la(r);
  Cpu8822b cpu(r);
  InOrderReader rd(_s.handle(), _s.context(), _c.depth);
  const uint32_t period5 = 512u << _c.la.rate_sel;
  const int32_t guard5 = _c.guard_us * 5;
  // fpvDROID: when the ADC is back at byte `at` of a bank, in fifths of a us after the bank is due: it is back at the
  // bank's first byte (period - guard) after due, and goes through the bank in one period. Each deadline is this
  // less some slack:
  //  - data packet k may start until the ADC is back at its descriptor, at chunk_off(k) - 24, less kPartMargin5.
  //    The chip takes a packet faster than the ADC writes one (16376 bytes in 38..49 us against 51 at 40 MS/s), so
  //    a part that starts ahead of the ADC stays ahead;
  //  - the bank may end until the ADC is back at its end, less kPartMargin5: after that the sentinel written behind
  //    it would land on the next revolution's samples;
  //  - the onboard program skips a bank that would start too late to go out whole before the ADC is back at its
  //    first byte: that time less kBankSend5 (skip5).
  const auto adc_back5 = [&](size_t at) {
    return static_cast<int32_t>(period5) - guard5 + static_cast<int32_t>(at * period5 / kBankBytes);
  };
  // fpvDROID: how late a bank may start before the onboard program skips it: 20 us at 40 MS/s, ~225 us at 20 MS/s
  // (0: never; so in gapped mode, where every round starts afresh). A bank that starts later has parts going out
  // after the ADC is back in it, and the chip often sends such a part short; a pause leaves several banks in a row
  // late, and the short banks end the run on the burst rule. Skipped at once, it costs one bank and the next is on
  // time. The measurements are in fpvDROID's patches/c2h-wedge.md.
  const uint32_t skip5 =
      _c.skip_late && !_c.gapped ? static_cast<uint32_t>(std::max(1, adc_back5(0) - kBankSend5)) : 0;

  uint8_t data_desc[24], trl_desc[24];
  desc(data_desc, kChunk);
  desc(trl_desc, kTrailerPayload);
  // Play RX (Uncle-Wade): a trailer is a trailer with bit 7 of its descriptor's byte 2 set too: the chip sets it on one
  // that comes a part early (an 8812BU on Windows: a8.00.80.80 .. 10). Compared byte for byte it was a framing fault,
  // a restart, instead of the one short bank it is.
  const auto is_trl = [&](const uint8_t *p) {
    return p[0] == trl_desc[0] && p[1] == trl_desc[1] && (p[2] & 0x7F) == trl_desc[2] &&
           std::memcmp(p + 3, trl_desc + 3, 9) == 0;
  };
  std::vector<uint8_t> bank(kBankBytes);
  constexpr int kFull = 16384, kCut = 15360; // fpvDROID: a whole transfer; a packet short of its end (see below)
  std::vector<uint8_t> mend(2 * kFull);
  bool seen[2] = {false, false};
  const auto t0 = clk::now();
  // Play League live gain (upstream b212d7a, 6b70d22). While the streamer runs the chip executes most register
  // writes with the data of the last control-IN transfer instead of the data sent, so each IGI register takes three
  // transfers: read the wanted byte from the table, write it (it lands as that byte either way), read it back. One
  // transfer per bank. A refused transfer goes again with the next bank; 16 failures end the run (a restart sets
  // the gain as before).
  struct {
    uint16_t reg;
    uint8_t keep; // bit 7 of the byte, not IGI
  } igi_reg[2] = {{0x0C50, 0}, {0x0E50, 0}};
  const bool live = _c.live_igi && _c.la.igi >= 0 && !_c.gapped && !_c.synthetic;
  int live_ph = -1, live_want = 0, live_applied = 0, live_fails = 0;
  const auto live_gain = [&] {
    if (live_ph < 0) {
      const int w = _c.live_igi->load(std::memory_order_relaxed) & 0x7F;
      if (w == live_applied)
        return;
      live_want = w;
      live_ph = live_fails = 0;
    }
    const auto &g = igi_reg[live_ph / 3];
    const uint8_t v = static_cast<uint8_t>(live_want | g.keep);
    try {
      switch (live_ph % 3) {
      case 0:
        r.r8(static_cast<uint16_t>(kIgiTabReg + v));
        live_ph++;
        break;
      case 1:
        r.w8(g.reg, v);
        live_ph++;
        break;
      default:
        if (r.r8(g.reg) == v) {
          if (++live_ph == 6) {
            live_applied = live_want;
            live_ph = -1;
          }
        } else if (++live_fails > 16) {
          throw std::runtime_error("live gain: the IGI write does not hold");
        } else {
          live_ph -= 2;
        }
      }
    } catch (const UsbError &e) {
      // Play RX (wifi-sdr-0016, after snokvist/wifi-sdr 9e101ae / 0664576): only a transfer the chip refused
      // (LIBUSB_ERROR_PIPE: about once in 4-6 minutes on some hosts, while bulk-IN goes on) is tried again. Anything
      // else, a timeout above all, ends the run as a fault: each try of a timed-out transfer blocked the stream for
      // the 1 s control timeout, so 16 of them held the picture for ~16 s.
      if (e.code != LIBUSB_ERROR_PIPE || ++live_fails > 16)
        throw;
      if (_c.gain_retries)
        ++*_c.gain_retries;
    }
  };
  // The whole start sequence; repeatable (load() halts and platform-resets the CPU first).
  const auto start = [&] {
    cpu.load(stream8822b_bin, stream8822b_bin_len);
    rx->apply(true); // MAC RX on, no frames accepted: the LA writer needs it
    la.configure(_c.la);
    for (auto &g : igi_reg)
      g.keep = r.r8(g.reg) & 0x80;
    live_ph = -1;
    live_applied = _c.la.igi;
    if (_c.synthetic) {
      std::vector<uint8_t> pat(kBankBytes);
      for (int b = 0; b < 2; b++) {
        for (size_t i = 0; i < kBankBytes; i++)
          pat[i] = fill(b, i);
        r.sram_write(La8822b::kRingOcp + static_cast<uint32_t>(b) * kBankBytes, pat.data(), pat.size());
      }
    }
    uint8_t trl[24 + kTrailerPayload] = {};
    std::memcpy(trl, trl_desc, 24);
    r.sram_write(kTrailerOcp, trl, sizeof trl);

    // fpvDROID: five more words: the wait before an RX DMA pulse (StreamCfg::unwedge_us, 0 for none), the
    // program's own note of when a request was written, its count of pulses, how late a bank may start before the
    // program skips it (skip5), and its count of banks skipped
    uint32_t state[15] = {0, 0, 0, 0, 0, _c.synthetic ? 0u : 1u, period5, static_cast<uint32_t>(guard5), 0,
                          _c.gapped ? 1u : 0u, _c.unwedge_us, 0, 0, skip5, 0};
    std::memcpy(&state[8], data_desc, 4);
    cpu.dmem_write(kStateOff, state, sizeof state);
    uint32_t rec[2][16] = {};
    for (int b = 0; b < 2; b++) {
      rec[b][0] = kBankCpu[b];
      for (int k = 0; k < 4; k++) {
        const uint32_t d = static_cast<uint32_t>(chunk_off(k) - 24);
        rec[b][1 + 2 * k] = kBankCpu[b] + d;
        rec[b][2 + 2 * k] = c2h_request(kBankC2h[b] + d);
      }
    }
    cpu.dmem_write(kRecOff, rec, sizeof rec);
    if (live) { // the last SRAM access before the CPU starts: it leaves the debug window on the table's page
      uint8_t tab[256];
      for (int i = 0; i < 256; i++)
        tab[i] = static_cast<uint8_t>(i);
      r.sram_write(kIgiTabOcp, tab, sizeof tab);
    }

    rd.start();
    rd.drain(10);  // fpvDROID: was 30 ms; a packet ships in ~40 us (see the Receiver's pause between starts)
    cpu.start();
    // Now and then (~1 start in 30, issue #2) the CPU stalls at its first MAC-register access (the LA
    // arm) until the host itself reads the MAC block; a read of 0x0003 or 0x0080 does not release it.
    // MEASURED: a stalled CPU armed exactly at the host's next 0x0568 read, ~20 ms later; polling
    // 0x7C0 from here on, 0 stalls in ~3000 starts against 47 in 1088 without (armed by the 1st read
    // in 97 %, else the 2nd).
    // Bounded: a synthetic run never arms, and in gapped mode the CPU may stop the LA again.
    const auto p0 = clk::now();
    while (r.r8(0x07C0) != 0xCB && clk::now() - p0 < std::chrono::milliseconds(1)) {
    }
  };
  // rd.next in slices of at most 20 ms, so that a stop request ends a long wait early.
  const auto next = [&](InOrderReader::Done &d, unsigned ms) {
    for (unsigned waited = 0;; waited += 20) {
      if (rd.next(d, std::min(20u, ms - waited)))
        return true;
      if (waited + 20 >= ms || (stop && *stop))
        return false;
    }
  };
  // The first bank is due one period + guard after the start. If it does not come within a few
  // periods, start again (a stalled start used to cost the 200 ms pkt_timeout_ms and a Receiver
  // restart); the last attempt waits the full pkt_timeout_ms before calling it a fault.
  const unsigned first_ms =
      std::max(20u, static_cast<unsigned>((4 * period_us() + std::max(_c.guard_us, 0)) / 1000));
  try {
    rx.emplace(r);
    la.snapshot(); // before cpu.load(): its SRAM writes move the debug window (0x0106 / 0x0140)
    start();

    // Play League: a bank the host collected too late mid-run (Windows pauses a bulk-IN read for a few hundred
    // us now and then: ~1-3 a minute per adapter) used to end the run, and the restart cost far more than the
    // bank. The bank is overrun either way - its trailer ends late ("deadline"), or the ADC overwrote a part's
    // CPU-written descriptor before it shipped ("framing", right length, wrong descriptor) - and the stream
    // carries on in step (the trailer's seq still checks), so drop just that bank, as at the start of a run.
    // Banks are timestamped on arrival, so a dropped one leaves no time shift.
    // Play RX (wifi-sdr-0013, after snokvist/wifi-sdr f4baead): the run ends only when a drop would make more than a
    // quarter of the banks of the last 0.5 s dropped (kDropShare, kDropWindowS; 2441 banks at 40 MS/s). Was: more
    // than 4 drops within 64 banks (13 ms at 40 MS/s), which one Windows pause of a few ms tripped: on an 8812BU on
    // Windows 8 restarts in a session (Play RX 0.9.5.0, 2026-12-09), each a ~55 ms hole. Upstream measured 0 restarts
    // through host stalls of 12-30 ms at 40 MS/s and 23-50 ms at 20 MS/s with its rule.
    const uint32_t drop_window = std::max<uint32_t>(64, static_cast<uint32_t>(kDropWindowS * 1e6 / period_us()));
    std::deque<uint32_t> recent_drops; // the banks dropped within the window, oldest first
    const auto drop_window_from = [&](uint32_t s) {
      while (!recent_drops.empty() && s - recent_drops.front() >= drop_window)
        recent_drops.pop_front();
    };
    const auto mid_drop = [&](uint32_t s, const std::string &why) {
      drop_window_from(s);
      if ((recent_drops.size() + 1) * kDropShare > drop_window)
        return false;
      recent_drops.push_back(s);
      st.mid_drops++;
      if (st.mid_drops <= 4 || st.mid_drops % 50 == 0)
        std::fprintf(stderr, "stream: bank %u %s, dropped (%u this run)\n", s, why.c_str(), st.mid_drops);
      return true;
    };
    unsigned odd_k = 0; // fpvDROID: packets put back together from a cut point other than 8192 (see below)
    constexpr unsigned kMaxStrays = 256;
    const auto stray = [&](uint32_t s, int part, const uint8_t *p, int n, unsigned &here) {
      if (st.strays < 8) {
        std::fprintf(stderr, "stream: stray bank %u part %d len %d:", s, part, n);
        for (int i = 0; i < std::min(n, 24); i++)
          std::fprintf(stderr, " %02x", p[i]);
        std::fprintf(stderr, "\n");
      }
      st.strays++;
      if (++here > kMaxStrays)
        throw std::runtime_error("framing: bank " + std::to_string(s) + ": more than " + std::to_string(kMaxStrays) +
                                 " strays");
    };
    // fpvDROID: the bank in hand cannot be completed (a packet of it came short of its end, below): dropped as a late
    // one is, among the first few of a run or mid-run. False: too many at once, the run ends.
    const auto drop_cut = [&](uint32_t s, int part, bool dropped_already) {
      st.cut++;
      if (dropped_already)
        return true;
      if (s < kStartGraceBanks) {
        if (st.start_late_skips++ < 4)
          std::fprintf(stderr, "stream: bank %u part %d cut short at the start of the run, dropped\n", s, part);
        return true;
      }
      return mid_drop(s, "part " + std::to_string(part) + " cut short");
    };
    for (uint32_t seq = 0;; seq++) {
      if (stop && *stop)
        break;
      int b = _c.gapped ? 0 : static_cast<int>(seq & 1);
      int part = 0;
      bool late_skip = false;
      bool lost_trailer = false; // Play RX (wifi-sdr-0014): this bank's trailer was lost; skipping to the next one
      unsigned strays_here = 0; // fpvDROID: strays skipped while this bank was read
      BankInfo bi;
      bi.seq = seq;
      bi.bank = b;
      bool stopped = false;
      while (part < 5) {
        InOrderReader::Done d;
        const bool first = seq == 0 && part == 0;
        const bool retry = first && st.start_retries < kStartRetries;
        if (!next(d, retry ? first_ms : _c.pkt_timeout_ms)) {
          if (stop && *stop) {
            stopped = true;
            break;
          }
          // fpvDROID: a wedged C2H engine is not worth another start (see c2h_wedged): say so at once, and the
          // Receiver gives up on the run so that its owner can open the adapter afresh
          if (c2h_wedged(r)) {
            st.wedged = true;
            throw std::runtime_error("C2H wedged (bank " + std::to_string(seq) + " part " + std::to_string(part) +
                                     ")" + chip_state(r, cpu));
          }
          const std::string why = first ? chip_state(r, cpu) : ""; // mid-stream the chip may not answer
          if (retry) {
            std::fprintf(stderr, "stream: no first packet in %u ms, starting again%s\n", first_ms, why.c_str());
            st.start_retries++;
            cpu.halt();
            rd.stop();
            start();
            continue;
          }
          throw std::runtime_error("no packet within timeout (bank " + std::to_string(seq) + " part " +
                                   std::to_string(part) + ")" + why);
        }
        if (d.status != LIBUSB_TRANSFER_COMPLETED)
          throw std::runtime_error("bulk-IN status " + std::to_string(d.status));
        const bool c2h = d.len >= 24 && (d.data[11] & 0x10);
        // fpvDROID: nor is a transfer of no length a packet of the stream can have one of its packets, whatever its
        // byte 11 says: a data packet, a trailer, the full transfer that starts a packet with bytes before it, or a
        // last data packet cut short with its trailer (both below). MEASURED on a Pixel 8 Pro at 40 MS/s, 11 new
        // starts in 3 minutes recorded: three were a 134..138-byte packet that is none of the stream's (the same
        // bytes each time, 0b b4 82 cd ...) and happens to have that bit set, and after a pause of the host come
        // bare 24-byte descriptors and pieces of packets. Skipped, the bank they were in comes one part short and
        // is dropped as any such bank; the run goes on. More than kMaxStrays in one bank still ends it.
        const bool shaped = d.len == static_cast<int>(24 + kChunk) || d.len == static_cast<int>(24 + kTrailerPayload) ||
                            d.len == kFull || d.len == kCut + static_cast<int>(24 + kTrailerPayload);
        if (!c2h || !shaped) {
          stray(seq, part, d.data, d.len, strays_here);
          rd.release();
          continue;
        }
        // AnalogRX: the late start (above) overruns the next bank too; the chip then sends that bank's trailer
        // early, one 16 KiB part short. Within the first banks of a run, drop the incomplete bank and go on.
        // Play League: mid-run the same overrun is dropped too (see mid_drop), once per bank.
        if (part < 4 && static_cast<size_t>(d.len) == 24 + kTrailerPayload && is_trl(d.data) &&
            (seq < kStartGraceBanks || late_skip || mid_drop(seq, "short (" + std::to_string(part) + " of 4 parts)"))) {
          if (seq < kStartGraceBanks && st.start_late_skips++ < 4)
            std::fprintf(stderr, "stream: bank %u short (%d of 4 parts) at the start of the run, dropped\n", seq, part);
          late_skip = true;
          rd.release();
          break;
        }
        // fpvDROID: a data packet can come with K bytes before it, K a multiple of the 1024-byte USB packet: a full
        // 16384-byte transfer with the packet's descriptor at K, and one of K - 8 bytes with the rest. Two things do
        // that (MEASURED on a Pixel 8 Pro at 20 MS/s; 10 of the odd ones recorded, the stream in step after each):
        //  - the onboard program freed the packet with an RX DMA pulse (SEND in stream8822b.S), and the K bytes are
        //    what had left the chip by then, the packet's own start: then all of it comes again. K is 8192 for a
        //    wedged packet (97 % of the wedges are at a bank's first packet, and the bank still ends inside its
        //    time, ~275 us after due of the 390 allowed), and 6144, 13312 or 14336 were seen where the pulse came on
        //    a packet that was only slow. The packet at K is whole.
        //  - the packet before came short of its last 1016 bytes (the chip, no pulse about it), so nothing ended its
        //    transfer and the next packet ran on in it: K is 15360 and the bytes before K are not the packet's
        //    start. The bank cannot be completed and is dropped; the packet at K is the next one, whole. Cut so, a
        //    bank's last data packet has the trailer straight after it instead, in one 15552-byte transfer.
        // Before, only K = 8192 was put right, and each of the others cost a new start (2 to 10 a minute).
        // Play RX (wifi-sdr-0014, after snokvist/wifi-sdr 3ef114e): a data part where the trailer belongs. An overrun
        // lost the trailer (and maybe more), and which bank and part this is cannot be told, so data parts are skipped
        // up to the next trailer, and every bank up to that trailer's is dropped, that one too (its parts may be
        // another bank's; at the seq jump below). Was: a framing fault, a restart. Upstream, one trailer lost in 500
        // at 40 MS/s: 60 restarts in 15 s before, 0 after, two banks dropped per loss.
        if (part == 4 && d.len == static_cast<int>(24 + kChunk)) {
          if (!lost_trailer) {
            if (!(seq < kStartGraceBanks || late_skip || mid_drop(seq, "its trailer lost (a data part where it belongs)")))
              throw std::runtime_error("framing: bank " + std::to_string(seq) + " part 4: a data part where the "
                                       "trailer belongs, " + hex12(d.data));
            lost_trailer = true;
            late_skip = true;
          }
          stray(seq, part, d.data, d.len, strays_here); // (more than kMaxStrays in one bank still end the run)
          rd.release();
          continue;
        }
        bool trailer = part == 4;
        const uint8_t *pkt = d.data;
        int len = d.len;
        if (!trailer && d.len == kFull) {
          std::memcpy(mend.data(), d.data, kFull);
          rd.release();
          const bool got = next(d, _c.pkt_timeout_ms) && d.status == LIBUSB_TRANSFER_COMPLETED;
          const int k = got ? d.len + 8 : 0;
          if (k < 1024 || k > kCut || k % 1024 || std::memcmp(mend.data() + k, data_desc, 12) != 0) {
            // not that: the full transfer was a stray. The one after it (still in hand, or not come yet) is for the
            // top of the loop to look at afresh.
            stray(seq, part, mend.data(), kFull, strays_here);
            continue;
          }
          std::memcpy(mend.data() + kFull, d.data, static_cast<size_t>(d.len));
          // (the second only ever with K = 15360, and not at a bank's last data packet, which the trailer follows)
          if (k != kCut || part == 3 || std::memcmp(mend.data(), mend.data() + k, static_cast<size_t>(kFull - k)) == 0) {
            st.mended++; // its own start, then all of it
            if (k != 8192 && (++odd_k <= 4 || odd_k % 50 == 0))
              std::fprintf(stderr, "stream: bank %u part %d: the packet came with its first %d bytes twice, put back "
                                   "together (%u such this run)\n", seq, part, k, odd_k);
          } else {       // the packet before, cut short, then this one: the next part
            if (!drop_cut(seq, part, late_skip))
              throw std::runtime_error("framing: bank " + std::to_string(seq) + " part " + std::to_string(part) +
                                       " cut short");
            late_skip = true;
            part++;
          }
          pkt = mend.data() + k;
          len = static_cast<int>(24 + kChunk);
        } else if (part == 3 && d.len == kCut + static_cast<int>(24 + kTrailerPayload) &&
                   std::memcmp(d.data, data_desc, 12) == 0 && is_trl(d.data + kCut)) {
          if (!drop_cut(seq, part, late_skip))
            throw std::runtime_error("framing: bank " + std::to_string(seq) + " part 3 cut short");
          late_skip = true;
          part = 4;
          trailer = true;
          pkt = d.data + kCut;
          len = static_cast<int>(24 + kTrailerPayload);
        }
        const uint8_t *want = trailer ? trl_desc : data_desc;
        const size_t want_len = 24 + (trailer ? kTrailerPayload : kChunk);
        if (static_cast<size_t>(len) != want_len || (trailer ? !is_trl(pkt) : std::memcmp(pkt, want, 12) != 0)) {
          // Play League: a data part of the right length whose descriptor the ADC overwrote (an overrun, see
          // mid_drop): keep reading the bank's parts so the stream stays in step, then drop the bank.
          const bool overrun = !trailer && static_cast<size_t>(len) == want_len && seq >= kStartGraceBanks &&
                               (late_skip || mid_drop(seq, "part " + std::to_string(part) + " overwritten (" + hex12(pkt) + ")"));
          if (!overrun)
            throw std::runtime_error("framing: bank " + std::to_string(seq) + " part " + std::to_string(part) +
                                     " len " + std::to_string(len) + " desc " + hex12(pkt));
          late_skip = true;
        }
        if (!trailer) {
          std::memcpy(bank.data() + chunk_off(part), pkt + 24, kChunk);
        } else {
          std::memcpy(bank.data(), pkt + 24, kPrefix);
          TrailerStamps ts;
          std::memcpy(&ts, pkt + 24 + kPrefix, sizeof ts);
          if (ts.seq != seq) {
            // fpvDROID: the onboard program skipped banks it was too late for, and counts them in the trailer: this is
            // the bank after them. Dropped banks to the caller; the stream is in step and on time again.
            // Play RX (wifi-sdr-0013): they count towards the drop share, as upstream's do, but do not end the run
            // here (the next overrun decides): a host too slow for the rate for a quarter of the time still restarts.
            const uint32_t jump = ts.seq - seq, chip = ts.skipped - st.skipped;
            // Play RX (wifi-sdr-0014): after a lost trailer the packets read since may be several banks': the jump
            // need not be the chip's skips alone, as long as it stays inside the drop window. A jump back is huge
            // here (unsigned) and still ends the run.
            const bool resync = lost_trailer && chip <= jump && jump <= drop_window;
            if (!resync && (chip != jump || jump > 100000))
              throw std::runtime_error("trailer seq " + std::to_string(ts.seq) + " != " + std::to_string(seq));
            if (resync) {
              // (the bank in hand went through mid_drop when its trailer was found lost; the trailer's bank is
              // dropped by late_skip, below)
              for (uint32_t i = seq + 1; i != ts.seq + 1; i++)
                if (!(i < kStartGraceBanks || mid_drop(i, "lost with a trailer")))
                  throw std::runtime_error("trailer seq " + std::to_string(ts.seq) + " != " + std::to_string(seq) +
                                           ": too many banks dropped");
              for (uint32_t i = 0; i < jump; i++)
                if (_c.on_drop)
                  _c.on_drop(seq + i < kStartGraceBanks);
            } else {
              drop_window_from(ts.seq);
              for (uint32_t i = seq; i != ts.seq && recent_drops.size() * kDropShare <= drop_window; i++)
                recent_drops.push_back(i);
              for (uint32_t i = 0; i < jump; i++) {
                st.mid_drops++;
                if (_c.on_drop)
                  _c.on_drop(seq + i < kStartGraceBanks);
              }
            }
            st.skipped += chip;
            if (chip && (st.skipped <= 8 || st.skipped % 500 < chip))
              std::fprintf(stderr, "stream: bank %u: the chip skipped %u bank(s) it was too late for (%u this run)\n",
                           ts.seq, chip, st.skipped);
            if (resync)
              std::fprintf(stderr, "stream: bank %u: in step again after a lost trailer (%u bank(s) dropped)\n",
                           ts.seq, jump + 1);
            seq = ts.seq;
            bi.seq = seq;
            b = _c.gapped ? 0 : static_cast<int>(seq & 1);
            bi.bank = b;
          }
          if (ts.pulses != st.rx_pulses) { // fpvDROID: the onboard program freed a stuck request (see SEND)
            if (ts.pulses <= 3 || ts.pulses % 200 == 0)
              std::fprintf(stderr, "stream: bank %u: the chip pulsed its RX DMA to free a stuck packet (%u this run, "
                                   "%u packets put back together), the bank ended %.0f us after due\n",
                           seq, ts.pulses, st.mended, static_cast<int32_t>(ts.end5 - ts.target5) / 5.0);
            if (_c.on_unwedge)
              for (uint32_t i = st.rx_pulses; i != ts.pulses; i++)
                _c.on_unwedge();
            st.rx_pulses = ts.pulses;
          }
          const int32_t end5 = static_cast<int32_t>(ts.end5 - ts.target5);
          bi.late_us = static_cast<int32_t>(ts.start5 - ts.target5) / 5.0;
          bi.ship_us = static_cast<int32_t>(ts.end5 - ts.start5) / 5.0;
          bi.end_us = end5 / 5.0;
          // fpvDROID: late is a part that started after the ADC came back to it, or a bank that ended after the ADC
          // came back to its end (adc_back5). Before, late was a bank that ended after the ADC came back to its
          // first byte: that dropped every bank of a host whose banks take a little longer to go out (an LG G7+ at
          // 40 MS/s), though each of their parts was read out ahead of the ADC.
          std::string late_why;
          // Play RX (Uncle-Wade): the parts' own stamps count only when they are times of this bank, in order from its
          // start to its end. An onboard program that does not write them (an old prebuilt one) would otherwise have
          // every bank late once the clock had gone far enough past what was lying there (~7 minutes).
          bool parts_ok = true;
          uint32_t part_prev = ts.start5;
          for (int k = 0; k < 3 && parts_ok; k++) {
            parts_ok = static_cast<int32_t>(ts.taken5[k] - part_prev) >= 0 && static_cast<int32_t>(ts.end5 - ts.taken5[k]) >= 0;
            part_prev = ts.taken5[k];
          }
          if (!parts_ok && st.parts_off++ == 0)
            std::fprintf(stderr, "stream: bank %u: the parts' stamps are no times of the bank: judged by its start and end\n", seq);
          for (int k = 0; k < (parts_ok ? 4 : 1) && late_why.empty(); k++) {
            const int32_t at5 = static_cast<int32_t>((k == 0 ? ts.start5 : ts.taken5[k - 1]) - ts.target5);
            if (at5 > adc_back5(chunk_off(k) - 24) - kPartMargin5)
              late_why = "part " + std::to_string(k) + " started " + std::to_string(at5 / 5) + " us after due";
          }
          if (late_why.empty() && end5 > adc_back5(kBankBytes) - kPartMargin5)
            late_why = "ended " + std::to_string(static_cast<int>(bi.end_us)) + " us after due";
          if (!_c.gapped && !late_why.empty()) { // gapped: the LA is stopped while a bank ships
            // AnalogRX: behind a USB hub the first bank of a run ships ~190 us late every time (the hub's
            // downstream link waking up), and the run used to fail on it, restart, and fail again for ever.
            // A late bank among the first few is dropped (its samples are partly overwritten); later ones
            // still end the run as before.
            if (seq < kStartGraceBanks) {
              late_skip = true;
              if (st.start_late_skips++ < 4)
                std::fprintf(stderr, "stream: bank %u %s at the start of the run, dropped\n", seq, late_why.c_str());
            } else if (late_skip || mid_drop(seq, late_why)) {
              late_skip = true;  // Play League: dropped mid-run instead of ending it (see mid_drop)
            } else {
              throw std::runtime_error("deadline: bank " + std::to_string(seq) + " " + late_why);
            }
          }
        }
        rd.release();
        part++;
      }
      if (stopped)
        break;
      if (late_skip) {  // AnalogRX: a late bank at the start of the run is not handed on (see above)
        seen[b] = true;
        if (_c.on_drop)  // fpvDROID: nor is one dropped mid-run; either way the caller hears of it now
          _c.on_drop(seq < kStartGraceBanks);
        continue;
      }
      // CPU-written windows: descriptors ([104,128) and the 24 bytes before chunks 1..3) and the
      // sentinel in the last sample. In live data the ADC must have overwritten all of them.
      uint8_t *tail = bank.data() + kBankBytes - 8;
      if (_c.synthetic) {
        for (size_t i = 0; i < kBankBytes - 8 && !bi.pattern_bad; i++) {
          bool win = false;
          for (int k = 0; k < 4; k++)
            win |= i >= chunk_off(k) - 24 && i < chunk_off(k);
          bi.pattern_bad = !win && bank[i] != fill(b, i);
        }
      } else if (seen[b]) {
        for (int k = 0; k < 4; k++)
          bi.stale |= std::memcmp(bank.data() + chunk_off(k) - 24, data_desc, 12) == 0;
        bi.stale |= std::memcmp(tail, kSentinel, 8) == 0;
      }
      seen[b] = true;
      st.banks++;
      st.stale += bi.stale;
      st.pattern_bad += bi.pattern_bad;
      st.late_max_us = std::max(st.late_max_us, bi.late_us);
      st.ship_max_us = std::max(st.ship_max_us, bi.ship_us);
      st.end_max_us = std::max(st.end_max_us, bi.end_us);
      if (live)
        live_gain();
      if (!on_bank(bank.data(), bi))
        break;
    }
  } catch (const std::exception &e) {
    st.error = e.what();
  }
  st.wall_s = std::chrono::duration<double>(clk::now() - t0).count();
  // fpvDROID: a run that failed waits for the chip before the chip is put back as it was, below: with the USB link
  // down none of that would reach it, and the next run would take the registers this one leaves for the chip's own.
  const bool failed = !st.error.empty();
  st.lost = failed && !_s.link_back(st.error);
  try {
    cpu.halt();
  } catch (...) {
  }
  rd.stop();
  if (failed && !st.lost) { // fpvDROID: made ready for the next start, the reader's transfers all in by now
    if (st.wedged) // (the Receiver allows that start one try)
      try {
        unwedge(r);
      } catch (...) {
      }
    st.port_reset = _s.relink(st.wedged);
  }
  la.restore();
  if (rx)
    rx->restore();
  return st;
}

} // namespace wsdr
