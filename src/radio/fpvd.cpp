// The bridge to fpvDROID's decoder (fpvd.h). Built with its sources (third_party/fpvdroid/CMakeLists.txt), where its
// namespace kp is another than kepyur's: nothing of the app's own radio may be included here.
#include "fpvd.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>

#include "radio/combine.h"  // fpvDROID's (this folder has one of its own)
#include "dc_restore.h"  // and the rest: its native/dsp
#include "log.h"
#include "video.h"

namespace {
std::atomic<void (*)(int, const char *)> g_log{nullptr};
}

namespace kp {  // its log.cpp, in place of it
void set_log_sink(LogSink) {}
void set_log_debug(bool) {}
void logf(LogLevel l, const char *fmt, ...) {
  const auto to = g_log.load();
  if (!to) return;
  char buf[1024];
  va_list ap;
  va_start(ap, fmt);
  std::vsnprintf(buf, sizeof buf, fmt, ap);
  va_end(ap);
  to(static_cast<int>(l), buf);
}
}  // namespace kp

namespace arx {

void set_fpvd_log(void (*log)(int, const char *)) { g_log = log; }

struct FpvdEngine::Block {
  kp::Demodulated d;
};
void FpvdEngine::Drop::operator()(Block *b) const { delete b; }

namespace {
// Of NTSC's 242 lines a field the middle 240, 480 to a picture, as kepyur's decoder and all that takes its pictures have
// it (its line 19 to 258 after the vertical sync; theirs begins one earlier)
constexpr int kCut = 1;
constexpr double kCoastS = 2;  // a signal gone altogether: snow for so long at most, then "no signal" (theirs: 5)

kp::DecoderOpts decoder_opts(const FpvdEngine::LineSink &lines) {
  kp::DecoderOpts o;
  o.coast_s = kCoastS;
  if (lines)
    o.lines = [lines](const kp::DrawnLine &l) {
      const int cut = l.pal ? 0 : kCut, active = (l.pal ? kp::kPal : kp::kNtsc).window.lines - 2 * cut;
      if (l.row >= cut && l.row < cut + active) lines({l.data, l.width, l.row - cut, l.field, active, l.pal});
    };
  return o;
}
}  // namespace

struct FpvdEngine::Impl {
  PictureSink pictures;
  std::function<void()> on_thread;
  std::mutex pm;  // spare blocks: their buffers are used again
  std::vector<BlockPtr> pool;
  // async pictures
  bool async = false;  // decode() thread
  std::mutex am;
  std::condition_variable acv;
  std::vector<uint8_t> waiting, held;
  FpvdPicture pic{};
  bool there = false, quit = false;
  std::thread th;
  kp::FrontEnd fe;  // last: it is gone before what its sink uses

  Impl(double fs, double shift, PictureSink p, const LineSink &l, std::function<void()> on)
      : pictures(std::move(p)), on_thread(std::move(on)),
        fe(fs, shift, [this](const kp::Frame &f) { frame(f); }, decoder_opts(l)) {}
  ~Impl() { stop(); }

  void frame(const kp::Frame &f) {
    if (!f.finished() || !pictures) return;
    const bool pal = f.height == kp::kPal.window.frame_lines();
    const int cut = pal ? 0 : 2 * kCut, h = f.height - 2 * cut;
    const FpvdPicture out{f.data + static_cast<size_t>(cut) * f.width * 4, f.width, h, pal};
    if (!async) return pictures(out);
    {
      std::lock_guard<std::mutex> l(am);
      waiting.resize(static_cast<size_t>(out.width) * h * 4);
      std::memcpy(waiting.data(), out.data, waiting.size());
      pic = out;
      there = true;  // (one still waiting is replaced: only the newest matters)
    }
    acv.notify_one();
    if (!th.joinable()) th = std::thread([this] { run(); });
  }
  void run() {
    if (on_thread) on_thread();
    std::unique_lock<std::mutex> l(am);
    for (;;) {
      acv.wait(l, [&] { return there || quit; });
      if (quit) return;
      std::swap(waiting, held);
      FpvdPicture p = pic;
      there = false;
      l.unlock();
      p.data = held.data();
      pictures(p);
      l.lock();
    }
  }
  void stop() {
    {
      std::lock_guard<std::mutex> l(am);
      quit = true;
    }
    acv.notify_one();
    if (th.joinable()) th.join();
    quit = there = false;
  }
};

FpvdEngine::FpvdEngine(double fs, double shift_hz, PictureSink pictures, LineSink lines, std::function<void()> on_thread)
    : _i(std::make_unique<Impl>(fs, shift_hz, std::move(pictures), lines, std::move(on_thread))) {}
FpvdEngine::~FpvdEngine() = default;

void FpvdEngine::set(const FpvdOpts &o) {
  kp::PictureOpts p;
  p.comb = o.comb;
  p.smooth_lines = o.smooth;
  p.hold_torn = o.hold;
  p.auto_levels = o.levels;
  p.noise_filter = o.noise;
  p.follow_carrier = o.recover;
  _i->fe.set_picture(p);
}

double FpvdEngine::fs_demod() const { return _i->fe.fs_demod(); }

FpvdEngine::BlockPtr FpvdEngine::demod(const cf *x, size_t n, bool gap, uint64_t lost) {
  BlockPtr b;
  {
    std::lock_guard<std::mutex> l(_i->pm);
    if (!_i->pool.empty()) b = std::move(_i->pool.back()), _i->pool.pop_back();
  }
  if (!b) b.reset(new Block);
  b->d.holes.clear();
  b->d.t_end = 0;
  kp::StreamCut cut;
  cut.lost = lost;
  cut.gap = gap && !lost;
  _i->fe.demod(x, n, b->d, cut);
  return b;
}

void FpvdEngine::drop(BlockPtr dropped, Block &next) {
  next.d.cut.lose(dropped->d.cut, dropped->d.d.size());
  std::lock_guard<std::mutex> l(_i->pm);
  _i->pool.push_back(std::move(dropped));
}

void FpvdEngine::decode(BlockPtr b) {
  _i->fe.decode(b->d);
  std::lock_guard<std::mutex> l(_i->pm);
  if (_i->pool.size() < 256) _i->pool.push_back(std::move(b));
}

const std::vector<float> &FpvdEngine::samples(const Block &b) { return b.d.d; }

void FpvdEngine::set_async(bool on) {
  if (on == _i->async) return;
  _i->async = on;
  if (!on) _i->stop();
}

FpvdStats FpvdEngine::stats() const {
  const kp::DecoderStats s = _i->fe.stats();
  FpvdStats o;
  o.acquiring = s.acquiring;
  o.pal = s.std_name[0] == 'P';
  o.colour = s.colour;
  o.holding = s.holding;
  o.coasting = s.coasting;
  o.tip = s.tip, o.blank = s.blank, o.sign = s.sign, o.lock_recent = s.lock_recent, o.burst_err = s.burst_err;
  o.line_us = s.line_us;
  o.lines = s.lines, o.lines_locked = s.lines_locked, o.fields = s.fields, o.frames = s.frames;
  o.acquisitions = s.acquisitions, o.losses = s.losses, o.rephases = s.rephases;
  o.fields_coasted = s.fields_coasted, o.lines_lost = s.lines_lost, o.rows_held = s.rows_held;
  o.wide = s.wide;
  return o;
}

struct FpvdAntennas::Impl {
  kp::Combiner comb{kp::Combiner::Stream{20e6, 0}};
  kp::DcRestore dc[2] = {kp::DcRestore(), kp::DcRestore()};
  bool repair = false;
  double gain = -2;
};

FpvdAntennas::FpvdAntennas() : _i(std::make_unique<Impl>()) {}
FpvdAntennas::~FpvdAntennas() = default;

void FpvdAntennas::new_adapter() { *_i = Impl{}; }  // (its time offset and its filter's time constant are its own)

void FpvdAntennas::reset(double fs, double shift_hz) {
  _i->comb.reset({fs, shift_hz}, false);
  for (auto &d : _i->dc) d.reset(fs);
  _i->repair = _want_repair && std::fabs(shift_hz) < kp::DcRestore::kNearHz;
}

void FpvdAntennas::cut() { _i->comb.cut(); }

void FpvdAntennas::process(cf *a, cf *b, size_t n, double gain_db) {
  if (gain_db != _i->gain) {
    _i->gain = gain_db;
    for (auto &d : _i->dc) d.at_gain(gain_db);
  }
  if (_i->repair) _i->dc[0].run(a, n), _i->dc[1].run(b, n);
  _i->comb.process(a, b, n);
}

FpvdAntennas::Stats FpvdAntennas::take_stats() {
  const kp::Combiner::Stats s = _i->comb.take_stats();
  return {s.snr_a_db, s.snr_b_db, s.snr_c_db, s.b_share, s.a_fade, s.rescued, s.coherence, s.lag, s.lag_measured};
}

}  // namespace arx
