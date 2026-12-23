// Play League: the HDZero half of the radio. Its watch runs kepyur's HDZero decoder as fpvDROID carries it on
// (third_party/kepyur native/dsp/hdz; github.com/Auburn/fpvDROID, GPL-2.0) the way their radios do, on fewer threads: the DSP thread unpacks a bank, follows the signal level with the gain and resamples it (40 -> 27 MS/s,
// the carrier to 0 Hz); the front-end thread finds the symbols (sync, FFT); the equalizer thread equalizes them,
// reads the data link and decodes each whole frame (block decode + colour, ~1.5 ms) to the FrameSink.
// With Diversity on both antennas go through the decoder, which combines them carrier by carrier (each has its own
// channel estimate, so a time offset between the two paths does not matter here).
#include "radio.h"
#include "perf.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <sstream>

#include "blocks.h"
#include "hdz_repair.h"
#include "log.h"
#include "receiver.h"
#include "stream88xx.h"
#include "tables.h"

#include <sys/resource.h>
#include <unistd.h>
#ifdef __APPLE__
#include <pthread.h>
#include <pthread/qos.h>
#endif

namespace kp {

namespace {
constexpr int kAvgCycles = 8;        // scattered-pilot cycles the front end's channel estimate averages
constexpr int kGainBanks = 488;      // the gain controller's stretch: 100 ms at 40 MS/s
constexpr double kGainStart = 12;    // dB a watch starts at (upstream)
constexpr double kTarget = 150, kLow = 85, kHigh = 260;  // rms of the samples, 12-bit ADC units (upstream rules.h)
constexpr double kUp = 6, kDown = 18;                    // dB per change at most
// Low latency: more than about a frame behind, what waits is dropped and the picture goes on from now. (Not the
// 8 ms of analog: a drop here costs the frame in hand and a new lock, a shorter wait catches up by itself.)
constexpr double kLowlatBehind = 0.020;
constexpr int64_t kHdzHuntMs = 2000;  // no frame this long: try the other band (Radio::_hnarrow)

void boost(const char *what) {
#ifdef __APPLE__
  pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
  (void)what;
#else
  const int rc = setpriority(PRIO_PROCESS, static_cast<int>(gettid()), -10);
  KP_LOGI("radio: %s thread nice -10: %s", what, rc == 0 ? "ok" : "refused");
#endif
}

double steady_s() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

// Path B of a bank the same way (I [35:24], Q [47:36], sign-extended).
void unpack16_b(const std::vector<uint8_t> &data, std::vector<int16_t> &out) {
  const size_t ns = data.size() / 8;
  out.resize(2 * ns);
  const uint8_t *p = data.data();
  for (size_t i = 0; i < ns; i++) {
    uint64_t w;
    std::memcpy(&w, p + 8 * i, 8);
    out[2 * i] = static_cast<int16_t>((static_cast<int64_t>(w << 28) >> 52) * 16);
    out[2 * i + 1] = static_cast<int16_t>((static_cast<int64_t>(w << 16) >> 52) * 16);
  }
}

// One bank of LA words -> int16 I, Q as wsdr_probe writes .cs16 (the LA value x 16): what the decoder was checked on.
void unpack16(const std::vector<uint8_t> &data, std::vector<int16_t> &out) {
  const size_t ns = data.size() / 8;
  out.resize(2 * ns);
  const uint8_t *p = data.data();
  for (size_t i = 0; i < ns; i++) {
    uint64_t w;
    std::memcpy(&w, p + 8 * i, 8);
    out[2 * i] = static_cast<int16_t>(wsdr::la_i(w) * 16);
    out[2 * i + 1] = static_cast<int16_t>(wsdr::la_q(w) * 16);
  }
}
}  // namespace

void Radio::start_hdz() {
  if (_hdz_started) return;
  _hdz_started = true;
  _hquit = false;
  _hfront = std::thread([this] { hdz_frontend_loop(); });
  _heqz = std::thread([this] { hdz_equalize_loop(); });
  KP_LOGI("radio: HDZero threads started");
}

void Radio::stop_hdz() {
  if (!_hdz_started) return;
  _hquit = true;
  _hfqcv.notify_all();
  _heqcv.notify_all();
  if (_hfront.joinable()) _hfront.join();
  if (_heqz.joinable()) _heqz.join();
  _hdz_started = false;
  {
    std::lock_guard<std::mutex> l(_hfqm);
    _hfq.clear();
  }
  {
    std::lock_guard<std::mutex> l(_heqm);
    _heq.clear();
  }
  _hrs.reset();
  _hrs_b.reset();
}

void Radio::reset_hdz() {
  _hrs.reset();
  _hrs_b.reset();
  {
    std::lock_guard<std::mutex> l(_hfqm);
    for (auto &f : _hfq)
      if (_hfpool.size() < 2 * kHdzFeQueue) _hfpool.push_back(std::move(f.y));
    _hfq.clear();
  }
  {
    std::lock_guard<std::mutex> l(_heqm);
    for (auto &e : _heq)
      if (_hepool.size() < kHdzEqQueue) _hepool.push_back(std::move(e.syms));
    _heq.clear();
  }
  std::lock_guard<std::mutex> l(_m);
  _hstat = {};
  _hfps = 0;
  _hosd = {};
}

void Radio::begin_watch_hdz() {
  start_hdz();
  _hwatch++;
  _hg_pow = 0;
  _hg_banks = 0;
  _hg_skip = false;
  _hgain_max = _rx ? _rx->caps().gain_max : 45;
  if (_hgain_max <= 0) _hgain_max = 45;
  std::lock_guard<std::mutex> l(_m);
  _hgain_ref = _gain_db >= 0 ? _gain_db : 30;  // the gate's scale (AGC: as the default 30 dB)
  _hgain = std::min(kGainStart, _hgain_max);
  _hgain_status = _hgain;
  _hlast_frame_ms = -1;
  _hhunt_ms = now_ms();
  _hlevel_rms = 0;
  _lv_comp_db = _lv_comp_next = static_cast<float>(_hgain_ref - _hgain);
  _lv_comp_delay = 0;
}

// Every 100 ms of samples: the level, and the gain moved towards the clean range when it is outside it.
void Radio::hdz_gain(const Bank &b) {
  (void)b;
  for (size_t i = 0; i + 1 < _hiq.size(); i += 32) {  // every 16th sample
    const double a = _hiq[i] / 16.0, q = _hiq[i + 1] / 16.0;
    _hg_pow += a * a + q * q;
  }
  if (++_hg_banks < kGainBanks) return;
  const double n = static_cast<double>(kGainBanks) * (_hiq.size() / 32);
  const double rms = std::sqrt(_hg_pow / std::max(n, 1.0));
  _hg_pow = 0;
  _hg_banks = 0;
  {
    std::lock_guard<std::mutex> l(_m);
    _hlevel_rms = rms;
  }
  if (_hg_skip) {  // this stretch holds samples of both gains
    _hg_skip = false;
    return;
  }
  if (rms >= kLow && rms <= kHigh) return;
  const double want = 20 * std::log10(kTarget / std::max(rms, 1e-3));
  const double g = std::clamp(_hgain + std::round(std::clamp(want, -kDown, kUp)), 0.0, _hgain_max);
  if (g == _hgain) return;
  KP_LOGD("hdzero gain: level %.0f, %.0f -> %.0f dB", rms, _hgain, g);
  _hgain = g;
  _hg_skip = true;
  _lv_comp_next = static_cast<float>(_hgain_ref - g);
  _lv_comp_delay = 8;  // the stream applies it ~6 banks on
  wsdr::RxSettings s = _rx->settings();
  s.agc = false;
  s.gain_db = g;  // the gain alone: the running stream follows it (wifi-sdr-0003 live gain), no restart
  _rx->set(s);
  std::lock_guard<std::mutex> l(_m);
  _hgain_status = g;
}

void Radio::handle_watch_hdz(Bank &b) {
  lowlat_thread();  // the DSP thread
  double req;
  {
    std::lock_guard<std::mutex> l(_m);
    req = _req_hz;
  }
  if (std::fabs(b.centre_hz + b.shift_hz - req) > 1e3 || b.fs != 40e6) return;  // from before the retune
  {  // the band: normal (720p60, 540p90, 1080p30) or narrow (540p60), by trying
    const int64_t now = now_ms();
    bool framing;
    {
      std::lock_guard<std::mutex> l(_m);
      framing = _hlast_frame_ms >= 0 && now - _hlast_frame_ms < 1000;
    }
    if (framing) _hhunt_ms = now;
    if (!framing && now - _hhunt_ms > kHdzHuntMs) {
      _hnarrow = !_hnarrow, _hhunt_ms = now, _hrs.reset();
      KP_LOGD("radio: HDZero, no picture: trying the %s band", _hnarrow ? "narrow (540p60)" : "normal");
    }
  }
  const bool two = _combine.load();
  if (!_hrs || b.shift_hz != _hrs_shift || two != (_hrs_b != nullptr)) {
    // the carrier sits at shift_hz (requested - hardware centre) in the samples
    const hdz::Band band = _hnarrow ? hdz::Band::Narrow : hdz::Band::Wide;
    _hrs = std::make_unique<hdz::Resampler>(b.shift_hz, band);
    _hrs_b = two ? std::make_unique<hdz::Resampler>(b.shift_hz, band) : nullptr;
    _hseq = b.seq - 1;  // (nothing before it to stand in for)
    _hrs_shift = b.shift_hz;
    _hwatch++;
    KP_LOGI("radio: HDZero%s, %s, carrier at %+.3f MHz of the centre %.1f MHz", _hnarrow ? " narrow" : "", two ? "antennas A + B" : "antenna A",
            b.shift_hz / 1e6, b.centre_hz / 1e6);
  } else if (b.gen != _fe_gen) {
    std::string why;
    if (_rx) why = _rx->status().last_fault;
    KP_LOGW("radio: stream restarted (gen %u, %s), HDZero front end keeps going", b.gen, why.c_str());
  }
  // Banks the stream lost: faint noise of their length in their place, told to the front end as such, so the symbols
  // after them come when they are due and the frame goes on without the few that were lost.
  const uint64_t missing = b.gen == _fe_gen && b.seq > _hseq + 1 ? b.seq - _hseq - 1 : 0;
  _hseq = b.seq;
  if (const size_t pairs = b.data.size() / 8; missing && pairs && missing <= hdz::kLostMost / pairs) {
    uint32_t seed = static_cast<uint32_t>(_hfilled.load());
    for (uint64_t k = 0; k < missing; k++) {
      for (auto *v : {&_hiq, &_hiqb}) v->resize(2 * pairs), hdz::placeholders(v->data(), v->size(), seed);
      hdz_send(pairs, two, true, b.t_s);
    }
    _hfilled += missing;
  }
  _fe_gen = b.gen;
  unpack16(b.data, _hiq);
  if (two) unpack16_b(b.data, _hiqb);
  unpack(b, _iq);                   // the spectrum (measure) and a recording
  unpack_b(b, _iqb);                // both paths, for a recording
  measure(b);
  record_bank(b);
  hdz_gain(b);
  hdz_send(_hiq.size() / 2, two, false, b.t_s);
}

// _hiq (and with both antennas _hiqb), `pairs` samples each, resampled and on to the front-end thread.
void Radio::hdz_send(size_t pairs, bool two, bool lost, double t_s) {
  std::vector<std::complex<float>> y, yb;
  {
    std::lock_guard<std::mutex> l(_hfqm);
    for (auto *v : {&y, &yb}) {
      if (_hfpool.empty() || (v == &yb && !two)) break;
      *v = std::move(_hfpool.back());
      _hfpool.pop_back();
    }
  }
  y.resize(_hrs->capacity(pairs));
  y.resize(_hrs->process(_hiq.data(), pairs, y.data()));
  if (two) {
    yb.resize(_hrs_b->capacity(pairs));
    yb.resize(_hrs_b->process(_hiqb.data(), pairs, yb.data()));  // (the same resampler, in step: the same count)
  }
  {
    std::lock_guard<std::mutex> l(_hfqm);
    // the front end is behind: drop the oldest block (it re-locks), never wait; low latency: all that waits
    const bool stale = _lowlat && !_hfq.empty() && steady_s() - _hfq.front().t_s > kLowlatBehind;
    while (!_hfq.empty() && (stale || _hfq.size() >= kHdzFeQueue)) {
      for (auto *v : {&_hfq.front().y, &_hfq.front().yb})
        if (v->capacity() && _hfpool.size() < 2 * kHdzFeQueue) _hfpool.push_back(std::move(*v));
      _hfq.pop_front();
      _hfdropped++;
    }
    _hfq.push_back(HBlock{std::move(y), std::move(yb), _hwatch, _hnarrow, _hrs_shift, t_s, lost});
  }
  _hfqcv.notify_one();
}

void Radio::hdz_frontend_loop() {
  boost("hdz front end");
  arx::perf::name_thread(_tag + " hdz front end");
  std::shared_ptr<hdz::FrontEnd> fe;  // shared with the batches the equalizer thread still holds
  uint64_t watch = 0;
  double busy = 0;
  int64_t t0 = now_ms();
  while (!_hquit && !_stop) {
    HBlock blk;
    bool have = false;
    {
      std::unique_lock<std::mutex> l(_hfqm);
      _hfqcv.wait_for(l, std::chrono::milliseconds(200), [&] { return !_hfq.empty() || _hquit || _stop; });
      if (!_hfq.empty()) {
        blk = std::move(_hfq.front());
        _hfq.pop_front();
        have = true;
      }
    }
    if (!have && fe) {  // 200 ms without samples: not watching HDZero now (or the stream stalled)
      fe.reset();
      std::lock_guard<std::mutex> l(_m);
      _hstat = {};
    }
    lowlat_thread();
    if (have) {
      const auto ta = std::chrono::steady_clock::now();
      const bool two = !blk.yb.empty();
      if (!fe || blk.watch != watch || fe->antennas() != (two ? 2 : 1)) {
        fe = std::make_shared<hdz::FrontEnd>(blk.shift, kAvgCycles, two ? 2 : 1,
                                             blk.narrow ? hdz::Band::Narrow : hdz::Band::Wide, hdz::kDcCornerHz);
        watch = blk.watch;
      }
      std::vector<hdz::EqIn> syms;
      {
        std::lock_guard<std::mutex> l(_heqm);
        if (!_hepool.empty()) {
          syms = std::move(_hepool.back());
          _hepool.pop_back();
        }
      }
      syms.clear();
      fe->push_sync(blk.y.data(), blk.y.size(), syms, two ? blk.yb.data() : nullptr, blk.lost);
      busy += std::chrono::duration<double>(std::chrono::steady_clock::now() - ta).count();
      {
        std::lock_guard<std::mutex> l(_heqm);
        if (syms.empty()) {
          if (_hepool.size() < kHdzEqQueue) _hepool.push_back(std::move(syms));
        } else {
          // the equalizer is behind: drop the oldest batch, never wait; low latency: all that waits
          const bool stale = _lowlat && !_heq.empty() && steady_s() - _heq.front().t_s > kLowlatBehind;
          bool gap = false;
          while (!_heq.empty() && (stale || _heq.size() >= kHdzEqQueue)) {
            if (_hepool.size() < kHdzEqQueue) _hepool.push_back(std::move(_heq.front().syms));
            _heq.pop_front();
            _hedropped++;
            if (_heq.empty()) gap = true;
            else _heq.front().gap = true;
          }
          _heq.push_back(HBatch{fe, std::move(syms), gap, blk.t_s});
        }
      }
      _heqcv.notify_one();
      std::lock_guard<std::mutex> l(_hfqm);
      for (auto *v : {&blk.y, &blk.yb})
        if (v->capacity() && _hfpool.size() < 2 * kHdzFeQueue) _hfpool.push_back(std::move(*v));
    }
    const int64_t t = now_ms();
    if (t - t0 >= 1000) {
      std::lock_guard<std::mutex> l(_m);
      if (fe) _hstat = fe->status();
      _hfload = busy / ((t - t0) / 1000.0);
      busy = 0;
      t0 = t;
    }
  }
}

void Radio::hdz_equalize_loop() {
  boost("hdz equalize");
  arx::perf::name_thread(_tag + " hdz decode");
  std::vector<uint8_t> rgbx(static_cast<size_t>(hdz::MAX_W) * hdz::MAX_H * 4);
  std::vector<std::vector<hdz::EqIn>> done;  // batches the equalizer gave back
  uint64_t frames_at = _hframes;
  double busy = 0;
  int64_t t0 = now_ms();
  uint64_t link_packets = 0;
  const void *link_fe = nullptr;
  double t_in = 0;  // when the samples of the batch in hand arrived
  // a frame's picture stream -> pixels -> the FrameSink (on this thread: ~1.5 ms a frame). Low latency: in strips of
  // 10 picture rows (80 lines) as they are equalized, each line at once to the LineSink (as two fields of 360 lines,
  // the way analog's come), the whole frame to the FrameSink with its last strip.
  // The mode (its size: hdz mode.h) comes with the cells; rgbx is sized for the largest.
  // Clean-up (set_hdz_clean): the blocks the decoder was unsure of are kept as they were (blocks.h Hide), then the
  // strays it was sure of are repaired (hdz_repair.h). Not the first in the narrow band: its frames are a whole number
  // of pilot cycles, so a bad carrier spoils the same blocks in every frame and what is kept is as wrong (a tester's
  // 540p60 recording: 41 glaring blocks a frame with it, 32 without; 13 with the repair alone).
  hdz::HideState hidden;
  hdz::HideCount judged;
  BlockRepair repair;
  bool cleaning = false;
  const void *clean_fe = nullptr;
  const hdz::FrontEnd *fe_now = nullptr;
  const hdz::FrontEnd::FrameFn on_cells = [&](const uint8_t *cells, size_t n, const hdz::Mode &f, int row0, int row1) {
    const bool clean = _hclean.load(std::memory_order_relaxed), hide = clean && f.band != hdz::Band::Narrow;
    if (clean != cleaning || clean_fe != fe_now) hidden.clear(), repair.clear(), cleaning = clean, clean_fe = fe_now;
    hdz::Hide h = hide ? hidden.from(f, row0, row1) : hdz::Hide{};
    if (hide) h.count = &judged;
    hdz::decode_rows(f, cells, n, rgbx.data() + static_cast<size_t>(8 * row0) * f.w * 4, 0, row1 - row0, nullptr, hide ? &h : nullptr);
    if (clean) repair.rows(rgbx.data(), f.w, f.h, row0, row1);
    if (_lines && _lowlat.load(std::memory_order_relaxed))
      for (int y = 8 * row0; y < 8 * row1; y++) {
        Line ln{rgbx.data() + static_cast<size_t>(y) * f.w * 4, f.w, y / 2, (y & 1) ? 0 : 1, f.h / 2, nullptr};
        ln.t_s = t_in;
        _lines(ln);
      }
    if (row1 != f.rows) return;
    _hframes++;
    if (_frames) _frames(Frame{rgbx.data(), f.w, f.h, nullptr});
    std::lock_guard<std::mutex> l(_m);
    _hlast_frame_ms = now_ms();
    _hmode = &f;
    _hblocks = judged.blocks.load(), _hbad = judged.bad.load(), _hrepaired = repair.repaired();
  };
  while (!_hquit && !_stop) {
    HBatch b;
    {
      std::unique_lock<std::mutex> l(_heqm);
      _heqcv.wait_for(l, std::chrono::milliseconds(200), [&] { return !_heq.empty() || _hquit || _stop; });
      if (!_heq.empty()) {
        b = std::move(_heq.front());
        _heq.pop_front();
      }
    }
    lowlat_thread();
    if (b.fe) {
      const auto ta = std::chrono::steady_clock::now();
      if (b.gap) b.fe->equalize_gap();  // symbols are missing: the frame in progress is dropped
      done.clear();
      b.fe->set_strips(_lowlat.load(std::memory_order_relaxed) ? 10 : 0);
      b.fe->set_doubt(_hclean.load(std::memory_order_relaxed));
      t_in = b.t_s;
      fe_now = b.fe.get();
      b.fe->equalize(std::move(b.syms), on_cells, done);  // (it keeps the batch a few rounds)
      if (const hdz::Osd &o = b.fe->osd(); o.packets != link_packets || b.fe.get() != link_fe) {
        std::lock_guard<std::mutex> l(_m);
        _hosd = o, link_packets = o.packets, link_fe = b.fe.get();
      }
      busy += std::chrono::duration<double>(std::chrono::steady_clock::now() - ta).count();
      b.fe.reset();
      std::lock_guard<std::mutex> l(_heqm);
      for (auto &v : done)
        if (_hepool.size() < kHdzEqQueue) _hepool.push_back(std::move(v));
    }
    const int64_t t = now_ms();
    if (t - t0 >= 1000) {
      const uint64_t f = _hframes;
      std::lock_guard<std::mutex> l(_m);
      _hfps = static_cast<float>((f - frames_at) * 1000.0 / (t - t0));
      frames_at = f;
      _heload = busy / ((t - t0) / 1000.0);
      busy = 0;
      t0 = t;
    }
  }
}

// The status's watch part while watching HDZero (under _m): the keys the analog watch has, for the UI, and HDZero's own.
void Radio::status_hdz(std::ostream &o) {
  // the front end's lock is its timing alone (it also comes and goes on a transmitter a channel away): locked
  // here means a picture, frames in the last second too
  const bool locked = _hstat.locked && _hfps > 0;
  const int64_t age = _hlast_frame_ms < 0 ? -1 : now_ms() - _hlast_frame_ms;
  // a mode the decoder does not take (720p50, 1080p24...), as the transmitter itself names it
  const hdz::StatusMode *other = _hstat.locked && !locked ? hdz::undecoded_mode(_hosd) : nullptr;
  std::string mode = locked && _hmode ? std::string(" ") + _hmode->name : other ? std::string(" ") + other->name + " (not supported yet)" : "";
  // the camera's shape, as the transmitter says it: 1 = 16:9 (squeezed into the 4:3 frame), 0 = 4:3, -1 not known
  const char *shape = locked && _hmode ? hdz::picture_aspect(*_hmode, _hosd) : nullptr;
  const int wide = !shape ? -1 : std::strcmp(shape, "16:9") == 0;
  o << ",\"video\":{\"locked\":" << (locked ? "true" : "false") << ",\"lock\":" << (locked ? 1 : 0)
    << ",\"std\":\"HDZero" << mode << "\",\"wide\":" << wide << ",\"fps\":" << _hfps << ",\"acquisitions\":0,\"losses\":0,\"rephases\":0"
    << ",\"clicks_repaired\":0,\"lines_kept\":0,\"colour\":true,\"hdz\":true"
    << ",\"sync\":" << (_hstat.locked ? "true" : "false") << ",\"carrier_hz\":" << _hstat.carrier_hz
    << ",\"clock_ppm\":" << _hstat.clock_ppm << ",\"evm_db\":" << _hstat.evm_db << ",\"frames\":" << _hstat.frames
    << ",\"dropped\":" << _hstat.dropped << ",\"frame_age_ms\":" << age << "}";
  {
    // each antenna's SNR as the front end reads it (0: none yet); what the two give together is their sum
    const bool two = _hstat.ants == 2;
    const double pa = two && _hstat.ant_snr_db[0] != 0 ? std::pow(10.0, _hstat.ant_snr_db[0] / 10) : 0;
    const double pb = two && _hstat.ant_snr_db[1] != 0 ? std::pow(10.0, _hstat.ant_snr_db[1] / 10) : 0;
    const auto db = [](double p) { return p > 0 ? 10 * std::log10(p) : -99.0; };
    o << ",\"antennas\":{\"combine\":" << (two ? "true" : "false") << ",\"snr_a\":" << db(pa) << ",\"snr_b\":" << db(pb)
      << ",\"snr_c\":" << db(pa + pb) << ",\"b_share\":" << (pa + pb > 0 ? pb / (pa + pb) : 0)
      << ",\"a_fade\":0,\"rescued\":0,\"coherence\":" << (pb > 0 ? 1 : 0) << "}";
  }
  o << ",\"hdz\":{\"fe_load\":" << _hfload << ",\"eq_load\":" << _heload << ",\"fe_dropped\":" << _hfdropped.load()
    << ",\"eq_dropped\":" << _hedropped.load() << ",\"banks_filled\":" << _hfilled.load() << ",\"blocks\":" << _hblocks.load()
    << ",\"bad_blocks\":" << _hbad.load() << ",\"repaired\":" << _hrepaired.load() << ",\"gain_db\":" << _hgain_status << ",\"level\":" << _hlevel_rms;
  std::string fc;  // the flight controller's name as the VTX sends it ("BTFL"): bytes off the air
  for (int i = 1; i < 5 && _hosd.have_status; i++)
    if (_hosd.status[i] > 0x20 && _hosd.status[i] < 0x7f) fc += static_cast<char>(_hosd.status[i]);
  o << ",\"link_packets\":" << _hosd.packets << ",\"fc\":\"" << fc << "\",\"vtx_temp\":" << int(_hosd.status[6]) << "}";
}

}  // namespace kp
