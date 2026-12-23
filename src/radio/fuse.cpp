// Fusion of the two antennas: see fuse.h. Built with -O3 -ffast-math (CMakeLists.txt): its loops are sums.
#include "fuse.h"

#include <algorithm>
#include <cmath>

namespace arx {

namespace {
constexpr double kForget = 0.5;  // what a block's correlations still count for one block later
constexpr double kLoad = 3e-2;   // added to the diagonal, as a part of the mean power: keeps the filters tame
// Diversity's output, signal to noise and ripple (dB): below kHi0 (and above kLo1) all fusion, above kHi1 none
constexpr double kHi0 = 10, kHi1 = 17, kLo0 = -6, kLo1 = -3;
constexpr int kIts = 1;        // a second round gains next to nothing
constexpr size_t kUse = 512;   // samples of each block the coefficients are worked out from: half of them do as well
}  // namespace

// sum of x[i] * conj(y[i])
static std::complex<double> corr(const float *xr, const float *xi, const float *yr, const float *yi, size_t n) {
  float re = 0, im = 0;
  for (size_t i = 0; i < n; i++) {
    re += xr[i] * yr[i] + xi[i] * yi[i];
    im += xi[i] * yr[i] - xr[i] * yi[i];
  }
  return {re, im};
}

// The coefficients w that bring sum(w[k] x_k) closest to the target: conj(R) w = p (Hermitian, positive: Cholesky)
bool Fuser::solve(const cd *p, cd *w) const {
  cd l[kN][kN];
  double tr = 0;
  for (int i = 0; i < kN; i++) tr += _c[i][i].real();
  const double load = kLoad * tr / kN + 1e-9;
  for (int j = 0; j < kN; j++)
    for (int i = j; i < kN; i++) {
      cd s = std::conj(_c[i][j]);  // <conj(x_i) x_j>
      if (i == j) s += load;
      for (int k = 0; k < j; k++) s -= l[i][k] * std::conj(l[j][k]);
      if (i == j) {
        if (!(s.real() > 0)) return false;
        l[j][j] = std::sqrt(s.real());
      } else l[i][j] = s / l[j][j].real();
    }
  cd z[kN];
  for (int i = 0; i < kN; i++) {
    z[i] = p[i];
    for (int k = 0; k < i; k++) z[i] -= l[i][k] * z[k];
    z[i] /= l[i][i].real();
  }
  for (int i = kN - 1; i >= 0; i--) {
    w[i] = z[i];
    for (int k = i + 1; k < kN; k++) w[i] -= std::conj(l[k][i]) * w[k];
    w[i] /= l[i][i].real();
  }
  return true;
}

void Fuser::block(cf *a, const cf *b, size_t n, cf dca, cf dcb, cf wa, cf wb) {
  if (n == 0 || n > kMax) return;
  {
    float *ar = _r[0] + kH, *ai = _i[0] + kH, *br = _r[1] + kH, *bi = _i[1] + kH;
    const float *pa = reinterpret_cast<const float *>(a), *pb = reinterpret_cast<const float *>(b);
    const float dar = dca.real(), dai = dca.imag(), dbr = dcb.real(), dbi = dcb.imag();
    for (size_t i = 0; i < n; i++) ar[i] = pa[2 * i] - dar, ai[i] = pa[2 * i + 1] - dai;
    for (size_t i = 0; i < n; i++) br[i] = pb[2 * i] - dbr, bi[i] = pb[2 * i + 1] - dbi;
  }
  alignas(64) float yr[kMax], yi[kMax], tr[kMax], ti[kMax];
  auto run = [&](const cf *w, size_t m) {  // the output of these coefficients
    std::fill(yr, yr + m, 0.f);
    std::fill(yi, yi + m, 0.f);
    for (int k = 0; k < kN; k++) {
      const float cr = w[k].real(), ci = w[k].imag();
      if (cr == 0 && ci == 0) continue;
      const float *xr = _r[k / kTaps] + kH - k % kTaps, *xi = _i[k / kTaps] + kH - k % kTaps;
      for (size_t i = 0; i < m; i++) yr[i] += cr * xr[i] - ci * xi[i], yi[i] += cr * xi[i] + ci * xr[i];
    }
  };
  cf w[kN] = {};
  w[kDelay] = wa;
  w[kTaps + kDelay] = wb;
  const size_t m = std::min(n, kUse);
  run(w, m);
  // how clean Diversity's output is: its strength should not vary, so what varies is noise or reflections (M2M4)
  float s2 = 0, s4 = 0;
  for (size_t i = 0; i < m; i++) {
    const float e = yr[i] * yr[i] + yi[i] * yi[i];
    s2 += e;
    s4 += e * e;
  }
  const double m2 = s2 / m, m4 = s4 / m, k = _init ? 0.3 : 1.0;
  _m2 += (m2 - _m2) * k;
  _m4 += (m4 - _m4) * k;
  const double sig = std::min(std::sqrt(std::max(0.0, 2 * _m2 * _m2 - _m4)), _m2);
  const double db = 10 * std::log10((sig + 1e-9) / (std::max(_m2 - sig, 1e-5 * _m2) + 1e-9));
  const double g = std::clamp((kHi1 - db) / (kHi1 - kHi0), 0.0, 1.0) * std::clamp((db - kLo0) / (kLo1 - kLo0), 0.0, 1.0);
  // The outputs would follow antenna A's phase, which spins as A fades out (FM would show it), and the sums over
  // several blocks need one phase throughout: turn coefficients so that their output carries on from the last ones'
  // where they meet, the first stretch of this block.
  auto carry_on = [&](cf *v) {
    cd c{};
    for (size_t i = 0; i < std::min<size_t>(n, 256); i += 4) {
      cf o{}, u{};
      for (int t = 0; t < kN; t++) {
        const cf x(_r[t / kTaps][kH - t % kTaps + i], _i[t / kTaps][kH - t % kTaps + i]);
        o += _w[t] * x;
        u += v[t] * x;
      }
      c += cd(o * std::conj(u));
    }
    const double mag = std::abs(c);
    if (!(mag > 0)) return;
    const cf turn(static_cast<float>(c.real() / mag), static_cast<float>(c.imag() / mag));
    for (int t = 0; t < kN; t++) v[t] *= turn;
  };
  if (_init) {
    carry_on(w);
  } else {
    std::copy(w, w + kN, _w);
    _init = true;
  }
  bool ok = false;
  if (g > 0) {
    // the correlations. One sum per lag; the same lag with both sides a sample further back differs by a sample at
    // each end
    auto at = [&](int path, int back, long i) { const long j = kH - back + i; return cd(_r[path][j], _i[path][j]); };
    auto diag = [&](int pu, int du, int pv, int dv) {
      cd s = corr(_r[pu] + kH - du, _i[pu] + kH - du, _r[pv] + kH - dv, _i[pv] + kH - dv, m);
      for (;;) {
        cd &e = _c[pu * kTaps + du][pv * kTaps + dv];
        e = e * kForget + s;
        if (++du >= kTaps || ++dv >= kTaps) break;
        s += at(pu, du, 0) * std::conj(at(pv, dv, 0)) - at(pu, du - 1, m - 1) * std::conj(at(pv, dv - 1, m - 1));
      }
    };
    for (int d = 0; d < kTaps; d++) {
      diag(0, d, 0, 0);
      diag(1, d, 1, 0);
      diag(1, d, 0, 0);
      if (d) diag(1, 0, 0, d);
    }
    cd p[kN];
    const float amp = static_cast<float>(std::sqrt(_m2));
    cf f[kN];
    ok = true;
    run(_w, m);  // starting from the coefficients in use
    for (int it = 0; it < kIts && ok; it++) {
      if (it) run(f, m);
      // the target: what came out, at a strength of 1 throughout
      for (size_t i = 0; i < m; i++) {
        const float q = 1.f / std::sqrt(yr[i] * yr[i] + yi[i] * yi[i] + 1e-9f);
        tr[i] = yr[i] * q;
        ti[i] = yi[i] * q;
      }
      cd z[kN];
      for (int t = 0; t < kN; t++)
        p[t] = _p[t] * kForget + corr(tr, ti, _r[t / kTaps] + kH - t % kTaps, _i[t / kTaps] + kH - t % kTaps, m);
      ok = solve(p, z);
      for (int t = 0; ok && t < kN; t++) f[t] = cf(z[t]);
    }
    if (ok) for (int t = 0; t < kN; t++) w[t] += (f[t] * amp - w[t]) * static_cast<float>(g);
    if (ok) std::copy(p, p + kN, _p), _g += g;
    carry_on(w);
  }
  if (!ok) {  // not in use: nothing to remember
    std::fill(&_c[0][0], &_c[0][0] + kN * kN, cd{});
    std::fill(_p, _p + kN, cd{});
  }
  _ng++;
  // out, moving linearly from the last block's coefficients to this one's
  std::fill(yr, yr + n, 0.f);
  std::fill(yi, yi + n, 0.f);
  alignas(64) float ramp[kMax];
  const float step = 1.f / static_cast<float>(n);
  for (size_t i = 0; i < n; i++) ramp[i] = static_cast<float>(static_cast<int>(i) + 1) * step;
  for (int t = 0; t < kN; t++) {
    const float cr = _w[t].real(), ci = _w[t].imag(), dr = w[t].real() - cr, di = w[t].imag() - ci;
    if (cr == 0 && ci == 0 && dr == 0 && di == 0) continue;
    const float *xr = _r[t / kTaps] + kH - t % kTaps, *xi = _i[t / kTaps] + kH - t % kTaps;
    for (size_t i = 0; i < n; i++) {
      const float ur = cr + dr * ramp[i], ui = ci + di * ramp[i];
      yr[i] += ur * xr[i] - ui * xi[i];
      yi[i] += ur * xi[i] + ui * xr[i];
    }
  }
  float *o = reinterpret_cast<float *>(a);
  for (size_t i = 0; i < n; i++) o[2 * i] = yr[i], o[2 * i + 1] = yi[i];
  std::copy(w, w + kN, _w);
  for (int p = 0; p < 2; p++) {
    std::copy(_r[p] + n, _r[p] + n + kH, _r[p]);  // (overlap is harmless: forwards)
    std::copy(_i[p] + n, _i[p] + n + kH, _i[p]);
  }
}

float Fuser::take_share() {
  const float s = _ng ? static_cast<float>(_g / static_cast<double>(_ng)) : 0.f;
  _g = 0;
  _ng = 0;
  return s;
}

}  // namespace arx
