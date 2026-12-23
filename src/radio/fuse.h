// Fusion: the two antennas of the 8812BU added through a short filter each, instead of one weight each (combine.h).
//
// Diversity's one weight per antenna is the best there is when all of the signal reaches an antenna at one moment.
// Off walls and the ground part of it arrives later, which weakens some frequencies and not others, differently on
// each antenna; and at 20 MS/s a good part of the noise lies outside the signal. A filter of kTaps samples per
// antenna can answer both. Its coefficients come from the signal itself: an FM carrier's strength never changes, so
// they are the ones that bring what comes out closest to a carrier of constant strength (the least-squares constant
// modulus method), worked out afresh every block (~50 us) with a memory of a few blocks.
//
// On a clean signal the filters can only add their own small errors, so what is used moves over to Diversity's
// weights as the signal gets clean, and also where there is no signal to go by (static stays static). The signal
// comes out kDelay samples (0.1 us) later than it went in, always, so moving between the two never shows.
#pragma once
#include <complex>
#include <cstddef>

namespace arx {

class Fuser {
public:
  using cf = std::complex<float>;
  static constexpr int kTaps = 5, kDelay = kTaps / 2;
  static constexpr size_t kMax = 1024;  // the longest block

  void reset() { *this = Fuser{}; }
  // a, b: the paths of one block, in step in time; dca, dcb: their DC; wa, wb: Diversity's weights for this block.
  // a is replaced by the fused signal.
  void block(cf *a, const cf *b, size_t n, cf dca, cf dcb, cf wa, cf wb);
  // How much of the output the filters made since the last call (0..1)
  float take_share();

private:
  using cd = std::complex<double>;
  static constexpr int kN = 2 * kTaps, kH = kTaps - 1;
  bool solve(const cd *p, cd *w) const;

  alignas(64) float _r[2][kH + kMax] = {}, _i[2][kH + kMax] = {};  // each path: the last kH samples, then the block
  cd _c[kN][kN] = {}, _p[kN] = {};  // over the last few blocks: x_u * conj(x_v), and target * conj(x_u) (lower half)
  double _m2 = 0, _m4 = 0;  // Diversity's output: its strength's moments
  cf _w[kN] = {};           // the coefficients at the end of the last block (output = sum of _w[k] * x_k)
  bool _init = false;
  double _g = 0;
  size_t _ng = 0;
};

}  // namespace arx
