// Static: what an analog screen shows with no signal. While the decoder has no lock, the receiver's own demodulated
// samples are drawn as they come, on a free-running line grid: snow, and whatever is left of a weak picture (rolling
// or slanted, as nothing is synchronised). Grey: a set without a colour burst shows no colour.
// One thread (the decoder's). Off costs nothing.
#pragma once
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <vector>

#include "video.h"

namespace arx {

class Snow {
public:
  static constexpr int kW = 720;

  // Which to show, the decoder's pictures or static? Its word that it is locked is not enough: noise passes for a
  // picture now and then for a few lines, and on a very weak signal it follows the lines but completes only a picture
  // or two a second. So: a field's worth of lines mostly in sync, and pictures arriving steadily. Static runs until
  // then, and is back at once when the lock goes, or after kStallS without a picture.
  // picture(): the decoder has one (any thread). true = show it.
  bool picture() {
    _came++;
    return _shown;
  }
  bool shown() const { return _shown; }
  void reset() { _shown = true, _streak = 0, _since = 0; }  // static switched off: every picture counts
  // After each block of n samples has been decoded
  void update(const kp::DecoderStats &s, size_t n, double fs) {
    const bool sure = !s.acquiring && s.lines >= 250 && s.lock_recent >= kSure;
    if (sure) _pal = s.std_name[0] == 'P';  // static is the size the last real picture was
    _good = !s.acquiring && (_good || sure);
    _since += n / fs;
    if (const int c = _came.exchange(0)) _streak += c, _since = 0;
    if (!_good || _since > (_shown ? kStallS : 0.05)) _streak = 0;
    _shown_s = _shown ? _shown_s + n / fs : 0;
    if (_shown_s > 2) _need = 4;
    if (!_good) _shown = false, _need = 4;
    else if (_shown && _since > kStallS) _shown = false, _need = 30;  // stuttering: don't flip back and forth
    else if (_streak >= _need) _shown = true;
  }
  static constexpr double kStallS = 0.1;
  static constexpr float kSure = 0.42f;

  // The next samples (MHz, at fs), after update(). lines (optional): each line as it is drawn, for the low latency window.
  void feed(const float *d, size_t n, double fs, double t_s, const kp::FrameSink &frame, const kp::LineSink *lines) {
    if (_shown) return;
    const kp::VideoStd &std = _pal ? kp::kPal : kp::kNtsc;
    if (_fs != fs || _std != &std) start(fs, std);
    for (size_t i = 0; i < n; i++) {
      // two one-pole low-passes at ~4 MHz: a video amplifier's bandwidth, so the grain is a pixel or two wide
      _l1 += _k * (d[i] - _l1);
      _l2 += _k * (_l1 - _l2);
      if ((i & 15) == 0) _sum += _l2, _sum2 += static_cast<double>(_l2) * _l2, _cnt++;
      if (_x >= _a0 && _px < kW && _row < _std->active) {
        while (_px < kW && _x >= _a0 + _px * _step) _line[_px++] = _l2;
      }
      _x += 1;
      if (_x >= _T) {
        _x -= _T;
        end_line(t_s, frame, lines);
      }
    }
  }

private:
  void start(double fs, const kp::VideoStd &std) {
    _fs = fs, _std = &std;
    _T = std.T_us * 1e-6 * fs, _a0 = std.a0_us * 1e-6 * fs, _step = std.aw_us * 1e-6 * fs / kW;
    _k = static_cast<float>(1 - std::exp(-2 * 3.14159265 * 4e6 / fs));
    _line.assign(kW, 0.f);
    _pic.assign(static_cast<size_t>(kW) * std.active * 2 * 4, 0);
    _x = 0, _px = 0, _row = 0, _field = 0;
  }
  void end_line(double t_s, const kp::FrameSink &frame, const kp::LineSink *lines) {
    if (_row < _std->active && _px == kW) {
      // black to white over +-2 standard deviations of what is coming in (at least what a plain picture spans)
      const float lo = _mean - 2 * _sd, g = 255.f / (4 * _sd);
      uint8_t *p = _pic.data() + static_cast<size_t>(_field == 0 ? 2 * _row + 1 : 2 * _row) * kW * 4;
      for (int x = 0; x < kW; x++) {
        const uint8_t v = static_cast<uint8_t>(std::clamp((_line[x] - lo) * g, 0.f, 255.f));
        p[4 * x] = p[4 * x + 1] = p[4 * x + 2] = v;
        p[4 * x + 3] = 0xff;
      }
      if (lines && *lines) (*lines)(kp::Line{p, kW, _row, _field, _std->active, _std, t_s});
    }
    _px = 0;
    if (++_row < (_std == &kp::kPal ? 312 : 262) + _field) return;  // 262.5 / 312.5 lines a field
    _row = 0;
    _field ^= 1;
    if (_cnt) {
      const double m = _sum / _cnt, var = std::max(0.0, _sum2 / _cnt - m * m);
      const float sd = std::max(0.4f, static_cast<float>(std::sqrt(var)));
      const float a = _levels ? 0.2f : 1.f;
      _mean += a * (static_cast<float>(m) - _mean), _sd += a * (sd - _sd);
      _levels = true;
      _sum = _sum2 = 0, _cnt = 0;
    }
    if (frame) frame(kp::Frame{_pic.data(), kW, _std->active * 2, _std});
  }

  double _fs = 0, _T = 0, _a0 = 0, _step = 1;
  const kp::VideoStd *_std = nullptr;
  float _k = 1, _l1 = 0, _l2 = 0, _mean = 0, _sd = 1.5f;
  bool _levels = false;
  double _sum = 0, _sum2 = 0;
  uint64_t _cnt = 0;
  std::atomic<bool> _shown{true};
  std::atomic<int> _came{0};    // the decoder's pictures since the last update()
  int _streak = 0;              // ... in a row, without a gap
  int _need = 4;                // ... this many to go back to them
  double _since = 0, _shown_s = 0;  // seconds since the last; seconds they have been shown
  bool _good = true, _pal = false;
  double _x = 0;                // sample within the line
  int _px = 0, _row = 0, _field = 0;
  std::vector<float> _line;
  std::vector<uint8_t> _pic;    // both fields' lines, each in its own place
};

}  // namespace arx
