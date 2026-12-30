// SPDX-License-Identifier: GPL-2.0-only
// MT7921AU backend for PlayRX on macOS.
// Uses BirriaSDR (MIT, third_party/birriasdr) for USB firmware load and IQ capture,
// and SkyTune's slow envelope AGC (GPL-2.0, mt7921_agc.*), then packs the IQ into
// the same 64 KiB 12-bit LA banks as the RTL8812BU streamer.
#include "mt7921_backend.h"
#include "mt7921_agc.h"

#include <birriasdr.h>
#include <libusb.h>
#include <log.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace arx {
namespace {

constexpr size_t kBankBytes = 0x10000;
constexpr size_t kBankSamples = kBankBytes / 8;  // 8192 complex samples
constexpr double kMtFullScale = 8192.0;           // BirriaSDR int16 I,Q scale
constexpr double kLaFullScale = 2048.0;           // PlayRX 12-bit signed LA I,Q

std::string explain(int rc) {
  switch (rc) {
    case BIRRIASDR_ERROR_BUSY: return "实时调谐瞬时未通过，已安全回退到原频点";
    case BIRRIASDR_ERROR_ACCESS: return "USB 接口访问权限不足";
    case BIRRIASDR_ERROR_STATE: return "固件停留在上一次的流状态，请重新插拔 MT7921AU 网卡";
    case BIRRIASDR_ERROR_NO_DEVICE: return "请确认使用 USB 3 口直连并已插好 MT7921AU 网卡";
    case BIRRIASDR_ERROR_UNSUPPORTED: return "需 USB 3 SuperSpeed 且为 BirriaSDR 已认证的 0E8D:7961 / 3574:6211 板卡";
    case BIRRIASDR_ERROR_COLD_BOOT: return "网卡处于冷启动状态，请重新插拔后再试";
    default: return birriasdr_strerror(rc);
  }
}

void check(int rc, const char *stage) {
  if (rc < 0)
    throw std::runtime_error(std::string("MT7921AU ") + stage + " 失败 (" + std::to_string(rc) + ")：" + explain(rc));
}

// Host 2:1 halfband decimator for BIRRIASDR_CHAIN_BOTH when the watch rate is 20 MS/s.
// BirriaSDR rejects its own decimator with two chains, so both chains are captured at
// 40 MS/s and decimated here. Same 47-tap Q15 halfband as BirriaSDR's decimate.c:
// flat to 8.5 MHz, -6 dB at 10 MHz, >=57 dB down from 11.5 MHz, 23-sample delay.
struct Halfband {
  static constexpr size_t kHist = 46;   // complex samples of history kept
  static const int32_t kTaps[12];
  int16_t hist[2 * kHist]{};
  std::vector<int16_t> work;

  void reset() { std::memset(hist, 0, sizeof hist); }

  // in/out: interleaved I,Q; count complex input samples (even), count/2 complex output samples.
  void run(const int16_t *in, size_t count, int16_t *out) {
    if (count < 2) return;
    const size_t total = 2 * (kHist + count);
    if (work.size() < total) work.resize(total);
    std::memcpy(work.data(), hist, 2 * kHist * sizeof(int16_t));
    std::memcpy(work.data() + 2 * kHist, in, 2 * count * sizeof(int16_t));
    for (size_t j = 0; j < count / 2; ++j) {
      const int16_t *center = work.data() + 2 * (2 * j + kHist / 2);
      int32_t is = int32_t(center[0]) << 14, qs = int32_t(center[1]) << 14;
      for (size_t t = 0; t < 12; ++t) {
        const std::ptrdiff_t k = 2 * (2 * std::ptrdiff_t(t) + 1);
        is += kTaps[t] * (int32_t(center[-k]) + center[k]);
        qs += kTaps[t] * (int32_t(center[1 - k]) + center[1 + k]);
      }
      const auto sat = [](int32_t a) {
        a = (a + (1 << 14)) >> 15;
        return static_cast<int16_t>(std::clamp(a, int32_t(INT16_MIN), int32_t(INT16_MAX)));
      };
      out[2 * j] = sat(is);
      out[2 * j + 1] = sat(qs);
    }
    std::memmove(hist, work.data() + 2 * count, 2 * kHist * sizeof(int16_t));
  }
};
const int32_t Halfband::kTaps[12] = {10399, -3351, 1878, -1209, 817, -557, 376, -247, 156, -92, 49, -27};

// BirriaSDR indexes devices by bus + USB address; PlayRX identifies adapters by bus + port path.
int find_device_index(uint16_t pid, int bus, const std::string &port) {
  const int count = birriasdr_get_device_count();
  check(count, "USB 枚举");
  std::vector<birriasdr_device_info> infos(static_cast<size_t>(count));
  for (int i = 0; i < count; ++i) check(birriasdr_get_device_info(uint32_t(i), &infos[i]), "设备检查");

  libusb_context *ctx = nullptr;
  if (libusb_init(&ctx) != 0) {
    for (int i = 0; i < count; ++i)
      if (infos[i].chipset == BIRRIASDR_CHIP_MT7921 && (infos[i].capabilities & BIRRIASDR_CAP_RX)) return i;
    throw std::runtime_error("MT7921AU 未找到可用的接收器（需 USB 3 且接口未被内核 Wi-Fi 驱动占用）");
  }
  std::unique_ptr<libusb_context, void (*)(libusb_context *)> guard(ctx, libusb_exit);
  libusb_device **list = nullptr;
  const ssize_t n = libusb_get_device_list(ctx, &list);
  int found = -1;
  for (ssize_t i = 0; i < n && found < 0; ++i) {
    libusb_device_descriptor dd{};
    if (libusb_get_device_descriptor(list[i], &dd) != 0) continue;
    if (dd.idProduct != pid || (dd.idVendor != 0x0e8d && dd.idVendor != 0x3574)) continue;
    const uint8_t b = libusb_get_bus_number(list[i]);
    const uint8_t addr = libusb_get_device_address(list[i]);
    uint8_t p[8];
    const int np = libusb_get_port_numbers(list[i], p, sizeof p);
    std::string pp;
    for (int k = 0; k < np; ++k) pp += (k ? "." : "") + std::to_string(p[k]);
    if (bus >= 0 && (int(b) != bus || pp != port)) continue;
    for (int j = 0; j < count; ++j) {
      if (int(infos[j].bus) == int(b) && int(infos[j].address) == int(addr) &&
          infos[j].chipset == BIRRIASDR_CHIP_MT7921 && (infos[j].capabilities & BIRRIASDR_CAP_RX)) {
        found = j;
        break;
      }
    }
  }
  if (list) libusb_free_device_list(list, 1);
  if (found < 0)
    throw std::runtime_error("MT7921AU 未找到可用的接收器（需 USB 3 且接口未被内核 Wi-Fi 驱动占用）");
  return found;
}

}  // namespace

struct Mt7921Stream::Impl {
  explicit Impl(Logger_t log) : log(std::move(log)) {}

  Logger_t log;
  birriasdr_dev_t *dev = nullptr;
  uint16_t pid = 0;
  int index = -1;
  wsdr::RxSettings set;
  wsdr::RxCaps caps;
  wsdr::RxStatus st;
  wsdr::BankSink sink;
  std::thread reader;
  std::mutex m;
  std::atomic<bool> active{false};

  uint32_t gen = 0, cfg = 0;
  uint64_t seq = 0, banks = 0, restarts = 0;
  std::chrono::steady_clock::time_point warmup_until, last_bank;
  bool stalled = false;
  double centre_hz = 0, fs = 40e6;
  bool agc = true;
  bool has_chain = false;   // device supports BIRRIASDR_CHAIN_BOTH
  bool two_paths = false;   // capturing both receive chains: A in the low 24 bits, B in the high
  bool host_decim = false;  // two-path 40 MS/s capture decimated to 20 MS/s here
  MtAgc level_a, level_b;
  Halfband hb_a, hb_b;
  std::vector<int16_t> scaled, sep_a, sep_b, dec_a, dec_b;
  std::vector<uint8_t> bank;
  size_t fill = 0;  // frames in the current 64 KiB bank
  std::string error;
  // Per-chain level diagnostics: prove that both chains carry samples.
  double acc_a = 0, acc_b = 0;
  uint64_t acc_n = 0, acc_total = 0;

  static void on_iq(const int16_t *iq, uint32_t n, uint64_t first, void *ctx) {
    static_cast<Impl *>(ctx)->deliver(iq, n, first);
  }

  static void on_gap(const birriasdr_recovery_event *ev, void *ctx) {
    static_cast<Impl *>(ctx)->gap(ev);
  }

  void gap(const birriasdr_recovery_event *ev) {
    fill = 0;
    level_a.cut();
    level_b.cut();
    hb_a.reset();
    hb_b.reset();
    ++gen;
    std::lock_guard<std::mutex> l(m);
    ++restarts;
    st.restarts = restarts;
    st.gen = gen;
    if (ev) st.error = "MT7921AU 数据流恢复：" + explain(ev->error);
    if (restarts <= 5 || restarts % 50 == 0)
      KP_LOGW("mt7921: 数据流恢复 #%llu (%d)：%s", (unsigned long long)restarts, ev ? ev->error : 0,
              ev ? explain(ev->error).c_str() : "未知");
  }

  void write_word(size_t at, int ai, int aq, int bi, int bq) {
    // 8822B LA word layout: path A I/Q [11:0]/[23:12], path B I/Q [35:24]/[47:36].
    const uint64_t w = uint64_t(uint16_t(ai) & 0xFFF) | (uint64_t(uint16_t(aq) & 0xFFF) << 12) |
                       (uint64_t(uint16_t(bi) & 0xFFF) << 24) | (uint64_t(uint16_t(bq) & 0xFFF) << 36);
    std::memcpy(bank.data() + 8 * at, &w, 8);
  }

  void emit_bank() {
    wsdr::BankMeta meta;
    meta.seq = seq++;
    meta.gen = gen;
    meta.cfg = cfg;
    meta.fs = fs;
    meta.centre_hz = centre_hz;
    meta.shift_hz = set.freq - centre_hz;
    meta.paths = two_paths ? 2 : 1;
    {
      std::lock_guard<std::mutex> l(m);
      ++banks;
      last_bank = std::chrono::steady_clock::now();
      stalled = false;
      st.banks = banks;
      st.centre_hz = centre_hz;
      st.fs = fs;
      st.gen = gen;
      st.cfg = cfg;
      st.error.clear();
    }
    const wsdr::BankSink s = sink;
    if (s) s(bank.data(), kBankBytes, meta);
    fill = 0;
  }

  void deliver_single(const int16_t *iq, uint32_t n) {
    // SkyTune uses its slow envelope tracker on every MT7921AU stream: BirriaSDR's
    // manual gain does not freeze every internal gain loop, so the input level can
    // move ~25 dB and lose FM sync without it.
    scaled.resize(2 * size_t(n));
    std::memcpy(scaled.data(), iq, 2 * size_t(n) * sizeof(int16_t));
    level_a.process(scaled.data(), n);
    const int16_t *p = scaled.data();
    for (uint32_t k = 0; k < n; k += 64) {
      acc_a += double(p[2 * k]) * p[2 * k] + double(p[2 * k + 1]) * p[2 * k + 1];
    }
    acc_n += (n + 63) / 64;  // sampled frames, the denominator of the RMS
    acc_total += n;
    report_levels();
    size_t i = 0;
    while (i < n) {
      const size_t take = std::min(size_t(n - i), kBankSamples - fill);
      for (size_t k = 0; k < take; ++k) {
        const int si = std::clamp(int(p[2 * (i + k)]) / 4, -2048, 2047);
        const int sq = std::clamp(int(p[2 * (i + k) + 1]) / 4, -2048, 2047);
        write_word(fill + k, si, sq, 0, 0);
      }
      fill += take;
      i += take;
      if (fill == kBankSamples) {
        emit_bank();
        if (!active.load()) return;
      }
    }
  }

  // Log the per-chain RMS once per second of captured audio. A silent chain
  // shows a zero or wildly different level, which tells "no antenna" apart
  // from "no signal on this frequency".
  void report_levels() {
    if (acc_n < 600000) return;  // about every 0.5 s at 40 MSps
    const double n = double(acc_n);
    const double rms_a = std::sqrt(acc_a / (2 * n));
    const double rms_b = std::sqrt(acc_b / (2 * n));
    KP_LOGI("mt7921: chains %s rms A=%.1f B=%.1f (frames=%llu)",
            two_paths ? "A+B" : "A  ", rms_a, rms_b, (unsigned long long)acc_total);
    acc_a = acc_b = 0;
    acc_n = 0;
  }

  void deliver_dual(const int16_t *iq, uint32_t n) {
    // BIRRIASDR_CHAIN_BOTH interleaves chain 0 then chain 1, sample by sample:
    // iq[4k..4k+1] is A (I,Q), iq[4k+2..4k+3] is B (I,Q). Mode 0x11 taps (12, 13)
    // carry a static DC offset per chain; each chain gets its own slow AGC, which
    // also AC-couples it and levels it for the diversity / fusion / fpvDROID path.
    const size_t frames = n / 2;
    if (!frames) return;
    sep_a.resize(2 * frames);
    sep_b.resize(2 * frames);
    for (size_t k = 0; k < frames; ++k) {
      sep_a[2 * k] = iq[4 * k];
      sep_a[2 * k + 1] = iq[4 * k + 1];
      sep_b[2 * k] = iq[4 * k + 2];
      sep_b[2 * k + 1] = iq[4 * k + 3];
    }
    level_a.process(sep_a.data(), frames);
    level_b.process(sep_b.data(), frames);
    // Level diagnostics on a sample of the frames only: squaring every sample
    // of two chains inside the USB callback is a cost the device cannot afford.
    for (size_t k = 0; k < frames; k += 64) {
      const double ai = double(sep_a[2 * k]), aq = double(sep_a[2 * k + 1]);
      const double bi = double(sep_b[2 * k]), bq = double(sep_b[2 * k + 1]);
      acc_a += ai * ai + aq * aq;
      acc_b += bi * bi + bq * bq;
    }
    acc_n += (frames + 63) / 64;  // sampled frames
    acc_total += frames;
    report_levels();
    const int16_t *pa = sep_a.data(), *pb = sep_b.data();
    size_t out_frames = frames;
    if (host_decim) {
      // 20 MS/s watch rate: decimate both chains 40 -> 20 MS/s (2:1 halfband).
      const size_t even = frames & ~size_t(1);
      if (!even) return;
      dec_a.resize(even);
      dec_b.resize(even);
      hb_a.run(pa, even, dec_a.data());
      hb_b.run(pb, even, dec_b.data());
      pa = dec_a.data();
      pb = dec_b.data();
      out_frames = even / 2;
    }
    size_t k = 0;
    while (k < out_frames) {
      const size_t take = std::min(out_frames - k, kBankSamples - fill);
      for (size_t j = 0; j < take; ++j) {
        const int ai = std::clamp(int(pa[2 * (k + j)]) / 4, -2048, 2047);
        const int aq = std::clamp(int(pa[2 * (k + j) + 1]) / 4, -2048, 2047);
        const int bi = std::clamp(int(pb[2 * (k + j)]) / 4, -2048, 2047);
        const int bq = std::clamp(int(pb[2 * (k + j) + 1]) / 4, -2048, 2047);
        write_word(fill + j, ai, aq, bi, bq);
      }
      fill += take;
      k += take;
      if (fill == kBankSamples) {
        emit_bank();
        if (!active.load()) return;
      }
    }
  }

  void deliver(const int16_t *iq, uint32_t n, uint64_t first) {
    if (!active.load() || !n) return;
    // BirriaSDR's packet-detect suppression adapts for up to ~600 ms after GO;
    // suppress the initial burst of zero-runs so the DSP does not acquire on it.
    if (std::chrono::steady_clock::now() < warmup_until) return;
    if (two_paths) deliver_dual(iq, n);
    else deliver_single(iq, n);
    (void)first;
  }

  double rate_of(int rate_sel) const { return rate_sel <= 1 ? 40e6 : 20e6; }
  uint32_t birria_rate(int rate_sel) const { return rate_sel <= 1 ? 40000000u : 20000000u; }
  double wanted_centre(const wsdr::RxSettings &s) const { return s.centre > 0 ? s.centre : s.freq; }

  // Non-throwing hardware operations: the DSP thread calls set() on every
  // analyser sweep step / retune, and an uncaught C++ exception there aborts
  // the whole process. Only open() (called from the adapter thread inside a
  // try/catch) is allowed to throw.
  int set_gain(const wsdr::RxSettings &s) {
    if (!dev) return 0;
    for (int attempt = 0; attempt < 10; ++attempt) {
      int rc = birriasdr_set_tuner_gain_mode(dev, s.agc ? 0 : 1);
      if (rc >= 0 && !s.agc)
        rc = birriasdr_set_tuner_gain(dev, int(std::clamp(std::lround(s.gain_db * 10.0), 0L, 900L)));
      if (rc != BIRRIASDR_ERROR_BUSY || attempt == 9) return rc;
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return BIRRIASDR_ERROR_BUSY;
  }

  int tune(double hz) {
    if (!dev) return 0;
    for (int attempt = 0; attempt < 10; ++attempt) {
      const int rc = birriasdr_set_center_freq(dev, uint64_t(std::llround(hz)));
      if (rc != BIRRIASDR_ERROR_BUSY || attempt == 9) return rc;
      std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    return BIRRIASDR_ERROR_BUSY;
  }

  void apply_gain(const wsdr::RxSettings &s) { check(set_gain(s), "设置增益"); }
  void apply_tune(double hz) { check(tune(hz), "调谐中心频点"); }

  // Report a failed live operation. Fatal firmware/USB states go up to the
  // application layer so it releases and reopens the adapter; transient BUSY
  // or UNSUPPORTED steps are logged and simply skipped (the next sweep step
  // or retune will try again).
  void live_error(int rc, const char *stage) {
    if (rc >= 0) return;
    KP_LOGW("mt7921: %s 失败 (%d)：%s", stage, rc, explain(rc).c_str());
    if (rc != BIRRIASDR_ERROR_BUSY && rc != BIRRIASDR_ERROR_UNSUPPORTED) {
      std::lock_guard<std::mutex> l(m);
      error = replug_hint();
      st.error = error;
      st.running = false;
      st.state = (rc == BIRRIASDR_ERROR_NO_DEVICE) ? wsdr::RxState::Lost : wsdr::RxState::Error;
    }
  }

  static std::string replug_hint() {
    return "MT7921AU 样本到达率过低或未通讯：请拔下网卡，等待约 2 秒后重新插入 USB 3 口"
           "（软件会自动重新连接，无需重启）";
  }

  void run_reader() {
    // 262144 samples (128 packets) queued in one go: the device's capture SRAM
    // overruns when the host does not keep its bulk-IN queue deep enough.
    const int rc = birriasdr_read_async(dev, &Impl::on_iq, this, 0, 262144);
    KP_LOGI("mt7921: read_async returned %d (active=%d, banks=%llu)", rc, int(active.load()),
            (unsigned long long)banks);
    if (!active.load()) return;  // a normal cancel
    {
      // A stranded RAM firmware state (BIRRIASDR_ERROR_STATE) is not cleared by
      // libusb_reset_device on macOS: the dongle needs a cold power cycle
      // (unplug/replug) to reload its MCU program. Tell the application layer
      // that the receiver is broken, so it releases the adapter and opens it
      // again as soon as the card comes back - no restart of the program needed.
      std::lock_guard<std::mutex> l(m);
      error = replug_hint();
      st.error = error;
      st.running = false;
      st.state = (rc == BIRRIASDR_ERROR_NO_DEVICE) ? wsdr::RxState::Lost : wsdr::RxState::Error;
      stalled = true;
      KP_LOGW("mt7921: 数据流停止 (%d)：%s", rc, explain(rc).c_str());
    }
  }

  void setup_recovery() {
    // Recovery is configured while idle; gaps notify the DSP of a discontinuity.
    check(birriasdr_set_recovery(dev, 3, &Impl::on_gap, this), "设置流恢复");
  }

  void start_reader() {
    if (reader.joinable()) {
      birriasdr_cancel_async(dev);
      reader.join();
    }
    fill = 0;
    level_a.cut();
    level_b.cut();
    hb_a.reset();
    hb_b.reset();
    ++gen;
    warmup_until = std::chrono::steady_clock::now() + std::chrono::milliseconds(600);
    // The firmware download and the capture setup happen inside read_async, before
    // the first bank. Give that a wide grace period, so a slow prepare is not
    // mistaken for a dead capture.
    last_bank = std::chrono::steady_clock::now() + std::chrono::seconds(12);
    stalled = false;
    active = true;
    reader = std::thread([this] { run_reader(); });
  }

  void stop_reader() {
    if (!active.exchange(false)) {
      if (reader.joinable()) reader.join();
      return;
    }
    if (dev) birriasdr_cancel_async(dev);
    if (reader.joinable()) reader.join();
  }
};

Mt7921Stream::Mt7921Stream(Logger_t log) : _p(std::make_unique<Impl>(std::move(log))) {}
Mt7921Stream::~Mt7921Stream() { close(); }

void Mt7921Stream::open(uint16_t pid, const wsdr::RxSettings &initial, int bus, const std::string &port) {
  close();
  auto &im = *_p;
  if (!is_mt7921_pid(pid)) throw std::invalid_argument("not an MT7921AU adapter");
  const int index = find_device_index(pid, bus, port);
  birriasdr_device_info info{};
  check(birriasdr_get_device_info(uint32_t(index), &info), "设备检查");
  birriasdr_dev_t *d = nullptr;
  int rc = birriasdr_open(&d, uint32_t(index));
  for (int attempt = 0; attempt < 3 && (rc == BIRRIASDR_ERROR_STATE || rc == BIRRIASDR_ERROR_BUSY); ++attempt) {
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    rc = birriasdr_open(&d, uint32_t(index));
  }
  check(rc, "打开 USB 设备");
  im.dev = d;
  im.index = index;
  im.pid = pid;
  im.set = initial;
  im.set.rate_sel = std::clamp(im.set.rate_sel, 1, 2);  // 40 MS/s native, 20 MS/s half-band
  im.has_chain = (info.capabilities & BIRRIASDR_CAP_CHAIN_SELECT) != 0;
  im.two_paths = im.set.path_b && im.has_chain;
  // Both chains capture at 40 MS/s. Decimating them to 20 MS/s here would put a
  // 12-tap halfband on every sample of two chains inside the USB callback, and
  // that callback cannot keep up: the device's capture SRAM overruns and the
  // stream reports "capture continuity lost" every few hundred milliseconds.
  im.host_decim = false;
  im.fs = im.two_paths ? 40e6 : im.rate_of(im.set.rate_sel);
  im.centre_hz = im.wanted_centre(im.set);
  im.agc = im.set.agc;
  im.bank.assign(kBankBytes, 0);
  im.level_a.reset();
  im.level_b.reset();
  im.hb_a.reset();
  im.hb_b.reset();
  try {
    // SkyTune enables this by default: without it the Wi-Fi PHY writes exact-zero
    // runs into capture SRAM on failed packet detects, blanking the analog FM carrier.
    check(birriasdr_set_packet_detect_suppression(d, 1), "包检测抑制");
    // BIRRIASDR_CHAIN_BOTH cannot be combined with BirriaSDR's own 2:1 decimator: always
    // capture both chains at 40 MS/s and decimate them here when 20 MS/s is wanted.
    check(birriasdr_set_sample_rate(d, im.two_paths ? 40000000u : im.birria_rate(im.set.rate_sel)), "设置采样率");
    if (im.two_paths) {
      // Both chains interleave at 40 MSps each (80 MSps in total). If the board or
      // firmware refuses that, fall back to chain 0 so the receiver still works.
      const int rc = birriasdr_set_receive_chain(d, BIRRIASDR_CHAIN_BOTH);
      if (rc < 0) {
        KP_LOGW("mt7921: 双链采集不可用 (%d)：%s，改用 A 单链", rc, explain(rc).c_str());
        im.two_paths = false;
        im.host_decim = false;
        check(birriasdr_set_receive_chain(d, BIRRIASDR_CHAIN_0), "选择接收链");
        check(birriasdr_set_sample_rate(d, im.birria_rate(im.set.rate_sel)), "设置采样率");
      }
    }
    im.setup_recovery();
    im.apply_tune(im.centre_hz);
    im.apply_gain(im.set);
  } catch (...) {
    birriasdr_close(d);
    im.dev = nullptr;
    throw;
  }
  // The chain fallback above can change the effective rate: recompute it.
  im.fs = im.two_paths ? (im.host_decim ? 20e6 : 40e6) : im.rate_of(im.set.rate_sel);
  im.caps = {};
  im.caps.pid = pid;
  im.caps.superspeed = true;
  im.caps.chip = "MT7921AU (BirriaSDR)";
  im.caps.min_rate_sel = 1;  // 40 MS/s native continuous
  im.caps.paths = im.two_paths ? 2 : 1;
  im.caps.gain_step = 1;
  im.caps.gain_max = 90;
  _caps = im.caps;
  im.st = {};
  im.st.state = wsdr::RxState::Closed;
  im.st.centre_hz = im.centre_hz;
  im.st.fs = im.fs;
  im.st.width = 40;
  im.error.clear();
  KP_LOGI("mt7921: opened %s [%04X:%04X] at %.0f MHz, %.0f MS/s (%s, agg=%s)", info.name, info.vid, info.pid,
          im.centre_hz / 1e6, im.fs / 1e6, im.two_paths ? (im.host_decim ? "A+B, host 2:1" : "A+B") : "A only",
          std::getenv("BIRRIASDR_AGG") ? std::getenv("BIRRIASDR_AGG") : "auto");
}

void Mt7921Stream::close() {
  auto &im = *_p;
  im.stop_reader();
  if (im.dev) {
    birriasdr_close(im.dev);
    im.dev = nullptr;
    KP_LOGI("mt7921: closed");
  }
  im.sink = nullptr;
  ++im.gen;
  std::lock_guard<std::mutex> l(im.m);
  im.st = {};
  im.st.state = wsdr::RxState::Closed;
}

void Mt7921Stream::start(wsdr::BankSink sink) {
  auto &im = *_p;
  if (!im.dev) throw std::logic_error("Mt7921Stream::start before open");
  if (im.active.load()) return;
  im.sink = std::move(sink);
  {
    std::lock_guard<std::mutex> l(im.m);
    im.st.running = true;
    im.st.state = wsdr::RxState::Starting;
  }
  try {
    im.start_reader();
  } catch (...) {
    im.active = false;
    std::lock_guard<std::mutex> l(im.m);
    im.st.running = false;
    im.st.state = wsdr::RxState::Error;
    throw;
  }
  {
    std::lock_guard<std::mutex> l(im.m);
    // The reader thread can fail before this point (a stranded firmware state
    // returns at once). Do not overwrite the error it reported: the application
    // layer has to see it to release the adapter and open it again.
    if (im.st.state == wsdr::RxState::Starting) im.st.state = wsdr::RxState::Streaming;
  }
}

void Mt7921Stream::stop() {
  auto &im = *_p;
  im.stop_reader();
  im.sink = nullptr;
  std::lock_guard<std::mutex> l(im.m);
  im.st.running = false;
  im.st.state = wsdr::RxState::Closed;
}

void Mt7921Stream::set(const wsdr::RxSettings &s) {
  auto &im = *_p;
  if (!im.dev) return;
  wsdr::RxSettings n = s;
  n.rate_sel = std::clamp(n.rate_sel, im.caps.min_rate_sel, 2);
  const bool want_both = n.path_b && im.has_chain;
  const bool chain_changed = want_both != im.two_paths;
  const double want_centre = im.wanted_centre(n);
  const bool want_decim = false;  // dual chains stay at 40 MS/s (see open())
  const double want_fs = want_both ? 40e6 : im.rate_of(n.rate_sel);
  const bool rate_changed = chain_changed || want_decim != im.host_decim || want_fs != im.fs;
  const bool agc_changed = n.agc != im.agc;
  const bool gain_changed = n.gain_db != im.set.gain_db;
  {
    std::lock_guard<std::mutex> l(im.m);
    im.set = n;
    ++im.cfg;
    im.st.cfg = im.cfg;
  }
  const bool was_active = im.active.load();
  int fatal = 0;
  const auto fail = [&](int rc, const char *stage) {
    im.live_error(rc, stage);
    if (rc < 0 && rc != BIRRIASDR_ERROR_BUSY && rc != BIRRIASDR_ERROR_UNSUPPORTED) fatal = rc;
  };
  if (chain_changed || rate_changed) im.stop_reader();
  if (chain_changed) {
    // Switching the receive chain is an idle-only BirriaSDR operation (stream stopped above).
    bool both = want_both;
    if (both) {
      fail(birriasdr_set_sample_rate(im.dev, 40000000u), "设置采样率");
      const int rc = birriasdr_set_receive_chain(im.dev, BIRRIASDR_CHAIN_BOTH);
      if (rc < 0) {
        KP_LOGW("mt7921: 切换双链失败 (%d)：%s，改用 A 单链", rc, explain(rc).c_str());
        both = false;
        fail(birriasdr_set_receive_chain(im.dev, BIRRIASDR_CHAIN_0), "选择接收链");
        fail(birriasdr_set_sample_rate(im.dev, im.birria_rate(n.rate_sel)), "设置采样率");
      }
    } else {
      fail(birriasdr_set_receive_chain(im.dev, BIRRIASDR_CHAIN_0), "选择接收链");
      fail(birriasdr_set_sample_rate(im.dev, im.birria_rate(n.rate_sel)), "设置采样率");
    }
    im.two_paths = both;
    im.host_decim = false;
    im.fs = both ? 40e6 : im.rate_of(n.rate_sel);
    im.caps.paths = both ? 2 : 1;
    _caps.paths = im.caps.paths;
    const int rc = im.tune(want_centre);
    fail(rc, "调谐中心频点");
    if (rc >= 0) im.centre_hz = want_centre;
  } else if (rate_changed) {
    if (want_both) {
      im.host_decim = want_decim;
    } else {
      fail(birriasdr_set_sample_rate(im.dev, im.birria_rate(n.rate_sel)), "设置采样率");
    }
    im.fs = want_fs;
  } else if (want_centre != im.centre_hz) {
    const int rc = im.tune(want_centre);
    fail(rc, "调谐中心频点");
    // Only advance the recorded centre when the radio accepted the tune;
    // otherwise the next set()/status() would think it is already there.
    if (rc >= 0) im.centre_hz = want_centre;
  }
  if (chain_changed || agc_changed || (!n.agc && gain_changed)) fail(im.set_gain(n), "设置增益");
  im.agc = n.agc;
  if (chain_changed || rate_changed || agc_changed) {
    im.level_a.reset();
    im.level_b.reset();
    im.hb_a.reset();
    im.hb_b.reset();
  }
  if (!fatal && (chain_changed || rate_changed) && was_active) im.start_reader();
  {
    std::lock_guard<std::mutex> l(im.m);
    im.st.centre_hz = im.centre_hz;
    im.st.fs = im.fs;
  }
}

void Mt7921Stream::reprogram() {
  auto &im = *_p;
  if (!im.dev) return;
  im.live_error(im.tune(im.centre_hz), "调谐中心频点");
  im.level_a.cut();
  im.level_b.cut();
  im.hb_a.reset();
  im.hb_b.reset();
  ++im.gen;
  std::lock_guard<std::mutex> l(im.m);
  im.st.gen = im.gen;
}

wsdr::RxStatus Mt7921Stream::status() const {
  auto &im = *_p;
  std::lock_guard<std::mutex> l(im.m);
  // No banks for 4 s while streaming: the USB capture is stalled (firmware not
  // communicating). Surface an actionable replug hint instead of silent no_signal,
  // and report the receiver as broken: the application then releases the adapter
  // and opens it again as soon as the card is plugged back in.
  if (!im.stalled && im.st.running && im.st.state == wsdr::RxState::Streaming &&
      std::chrono::steady_clock::now() - im.last_bank > std::chrono::seconds(4)) {
    im.stalled = true;
    im.error = Impl::replug_hint();
    im.st.error = im.error;
    im.st.running = false;
    im.st.state = wsdr::RxState::Error;
    KP_LOGW("mt7921: %s", im.error.c_str());
  }
  return im.st;
}

}  // namespace arx
