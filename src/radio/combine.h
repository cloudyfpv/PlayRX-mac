// Two-antenna video: path A and path B of the 8812BU combined into one stream before FM demodulation (maximal-ratio
// combining).
//
// One chip and one clock, but not on every adapter are the two paths in step: most measure 0 samples apart, wifi-sdr
// measured B ~146 ns (6 samples at 40 MS/s) ahead of A on one. A time offset is a phase that grows with frequency,
// which one phase per block cannot undo: added as they come, such paths cancel parts of the band (at 3 samples of
// 20 MS/s the picture is gone). So the offset is measured from the paths' own correlation at each lag, once at the
// start and then every half second, and the leading path is delayed by that many whole samples. A measurement
// counts only when one lag stands out clearly; until one does, the paths are taken as they come. The offset belongs
// to the adapter, not the signal: reset() keeps what was measured at each sample rate. (The measurement is
// fpvDROID's, github.com/Auburn/fpvDROID, GPL-2.0, native/radio/combine.*.)
//
// Every block of kBlock samples: each path's signal and noise power (the M2M4 estimator: the FM carrier has a
// constant envelope, so  S = sqrt(2 M2^2 - M4),  N = M2 - S), and the phase of B relative to A (from their
// cross-correlation). B is turned into step with A, and each path is weighted by its amplitude / noise
// (sqrt(S) / N), so a faded or missing antenna drops out by itself and two good ones add up (~3 dB more SNR,
// and far fewer of the deep fades that make sparkles). Weights move smoothly from block to block.
#pragma once
#include <complex>
#include <cstddef>
#include <cstdint>

#include "fuse.h"

namespace arx {

using cf = std::complex<float>;

class Combiner {
public:
  static constexpr size_t kBlock = 1024;
  static constexpr int kMaxLag = 12;  // the largest time offset between the paths looked for, in samples

  // Start afresh at sample rate fs (a new carrier, combining switched on): only the offsets measured are kept.
  void reset(double fs);
  // Another adapter: the offsets measured are forgotten too.
  void forget();
  // Fusion (fuse.h) in place of one weight per path: takes effect with the next process()
  void set_fusion(bool on) {
    if (on && !_fusion) _fuse.reset();
    _fusion = on;
  }
  // The next process() does not follow on from the last one (the stream restarted, banks lost).
  void cut() { _cut = true; }
  // a: path A, replaced by the combined stream; b: path B (DSP thread only, like take_stats). A bank at a time.
  void process(cf *a, const cf *b, size_t n);  // in blocks of kBlock (a shorter last block is fine)

  struct Stats {
    float snr_a_db = -99, snr_b_db = -99, snr_c_db = -99;  // per path and combined (sum), wideband, dB
    float b_share = 0;      // B's part of the combined signal-to-noise (0 = A only, 0.5 = equal, 1 = B only)
    float a_fade = 0;       // fraction of the time A alone was below kFadeDb ...
    float rescued = 0;      // ... of which the combined stream was back above it
    float coherence = 0;    // |correlation| of A and B (1 = the same signal, 0 = no relation)
    int lag = 0;               // samples path B leads path A by, as compensated (negative: A leads)
    float fused = 0;           // how much of the stream Fusion's filters made (0: Diversity's weights throughout)
    bool lag_measured = false; // false: none has stood out yet at this sample rate
  };
  // averages since the last call (call ~1/s)
  Stats take_stats();
  static constexpr float kFadeDb = 6;  // wideband SNR below which the picture starts to sparkle (roughly)

private:
  void block(cf *a, const cf *b, size_t n);
  void measure_lag(const cf *a, const cf *b);
  void pick_lag();
  // time offset between the paths
  static constexpr int kLags = 2 * kMaxLag + 1;
  double _fs = 40e6;
  int _lag = 0;
  bool _lag_measured = false;
  bool _cut = true;
  cf _tail_a[kMaxLag] = {}, _tail_b[kMaxLag] = {};  // each path's last samples of the previous process()
  double _q[kLags] = {}, _qp = 0;  // the measurement under way: |correlation|^2 per lag, and the powers' product
  int _slices = 0;
  int64_t _lag_wait = 0;  // samples until the next measurement
  static constexpr size_t kKnownCount = 3;
  struct Known {
    double fs = 0;
    int lag = 0;
  } _known[kKnownCount];  // measured so far (40, 20 MS/s, one more)
  bool _fusion = false;
  Fuser _fuse;
  bool _init = false;
  cf _dca{}, _dcb{};
  double _m2a = 0, _m4a = 0, _m2b = 0, _m4b = 0;
  std::complex<double> _c{};
  double _noise_a = 0, _noise_b = 0;  // noise power of each path, averaged slowly
  cf _wa{1, 0}, _wb{0, 0};  // the weights in effect at the end of the last block
  // stats
  double _sa = 0, _sb = 0, _sc = 0, _share = 0, _coh = 0;
  size_t _nb = 0, _fade = 0, _resc = 0;
};

}  // namespace arx
