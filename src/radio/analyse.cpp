#include "analyse.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>

#include "band.h"  // HDZero's symbol timing (dsp/hdz)
#include "fft.h"
#include "spectrum.h"

namespace arx {
namespace {
using cf = std::complex<float>;
constexpr int kN = 1024;             // one look: 25.6 us, 39 kHz bins
constexpr double kSpan = 16.5;       // MHz usable either side of a step's centre
constexpr double kSpan24 = 18.5;     // 2.4 GHz: a little of the filter's slope too, or the band's edges are not seen
constexpr double kDc = 1.5;          // MHz around the centre the chip's DC filter spoils
constexpr float kNaN = std::numeric_limits<float>::quiet_NaN();

int64_t ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
float db(double p) { return static_cast<float>(10 * std::log10(p + 1e-20)); }

template <class T>
T quantile(std::vector<T> v, double q) {
  if (v.empty()) return T{};
  const size_t k = std::min(v.size() - 1, static_cast<size_t>(q * v.size()));
  std::nth_element(v.begin(), v.begin() + k, v.end());
  return v[k];
}

// 20 MHz Wi-Fi channels at 5 GHz
std::vector<int> wifi5() {
  std::vector<int> v;
  for (int c = 36; c <= 64; c += 4) v.push_back(c);
  for (int c = 100; c <= 144; c += 4) v.push_back(c);
  for (int c = 149; c <= 177; c += 4) v.push_back(c);
  return v;
}
}  // namespace

Analyser::Band Analyser::band_of(const std::string &s) {
  return s == "fpv" ? Band::Fpv : s == "5g" ? Band::All5 : s == "2g" ? Band::G24 : Band::Check;
}

void Analyser::Grid::init(double lo_mhz, double hi_mhz) {
  lo = lo_mhz;
  const size_t n = static_cast<size_t>(std::lround((hi_mhz - lo_mhz) / kCell));
  mean.assign(n, kNaN), peak.assign(n, kNaN), med.assign(n, kNaN), occ.assign(n, kNaN);
}

void Analyser::start(Band b) {
  std::lock_guard<std::mutex> l(_m);
  _g5.init(5150, 5990);
  _g24.init(2400, 2484);
  _src.clear();
  std::fill(std::begin(_hop), std::end(_hop), 0.f);
  _hop_db = _hop_duty = 0;
  _overload_ms = 0;
  _band = b;
  _pass = 0;
  _done = _total = 0;
  _checking = b == Band::Check;
  _checked = false;
  plan_locked();
  _total = _checking ? _plan.size() : 0;
  _seq++;
}

void Analyser::set_band(Band b) {
  std::lock_guard<std::mutex> l(_m);
  if (_g5.mean.empty()) _g5.init(5150, 5990), _g24.init(2400, 2484);
  _band = b;
  _checking = b == Band::Check;
  _done = 0;
  plan_locked();
  _total = _checking ? _plan.size() : 0;
  _seq++;
}

void Analyser::plan_locked() {
  _plan.clear();
  _at = 0;
  auto sweep = [&](double lo, double hi, bool odd) {
    for (double c = lo + (odd ? 15 : 0); c <= hi; c += 30) _plan.push_back(c * 1e6);
  };
  auto fpv = [&](bool odd) { sweep(5650, 5950, odd); };
  auto all5 = [&](bool odd) { sweep(5165, 5975, odd); };
  auto g24 = [&] { for (double c : {2422., 2442., 2462.}) _plan.push_back(c * 1e6); };  // (40 MHz wide: 2422 .. 2462)
  switch (_band) {
  case Band::Check: all5(false), g24(), all5(true), g24(), fpv(false), g24(), fpv(true); break;
  case Band::Fpv: fpv(_pass & 1); break;
  case Band::All5: all5(_pass & 1); break;
  case Band::G24: g24(); break;
  }
  _pass++;
}

double Analyser::next_centre() {
  std::lock_guard<std::mutex> l(_m);
  if (_at >= _plan.size()) {
    if (_band == Band::Check) _band = Band::Fpv;
    plan_locked();
  }
  return _plan[_at++];
}

void Analyser::add(const Step &s) {
  const double cm = s.centre_hz / 1e6;
  const bool g24 = cm < 3000;
  const double span = g24 ? kSpan24 : kSpan;
  const double base = g24 ? 2400 : 5150, top = g24 ? 2484 : 5990;
  // the grid's cells this step covers
  const int c0 = static_cast<int>(std::ceil((std::max(base, cm - span) - base) / kCell));
  const int c1 = static_cast<int>(std::floor((std::min(top, cm + span) - base) / kCell));
  const int nc = c1 - c0;
  const int looks = static_cast<int>(s.a.size() / kN);
  if (nc < 8 || looks < 64) return;
  auto mhz = [&](int c) { return base + (c0 + c + 0.5) * kCell; };  // a cell's middle
  auto dc = [&](int c) { return std::fabs(mhz(c) - cm) < kDc; };

  // ---- the level of every cell in every look
  std::vector<float> win(kN);
  for (int i = 0; i < kN; i++) win[i] = static_cast<float>(0.5 - 0.5 * std::cos(2 * M_PI * i / kN));
  std::vector<int> b0(nc), b1(nc);  // its FFT bins (-512..511)
  const double bin = kFs / kN / 1e6;
  for (int c = 0; c < nc; c++) {
    b0[c] = static_cast<int>(std::lround((mhz(c) - kCell / 2 - cm) / bin));
    b1[c] = std::max(b0[c] + 1, static_cast<int>(std::lround((mhz(c) + kCell / 2 - cm) / bin)));
  }
  // full scale (amplitude 2048) in one bin = 0 dB, on the scale of kGainDb whatever this step ran at
  const float ref = static_cast<float>(std::pow(10.0, (kGainDb - s.gain_db) / 10) / std::pow(2048.0 * kN / 2, 2));
  std::vector<cf> x(kN);
  float beyond = 0;  // the strongest thing past the cells' edges in the last look (it leaves skirts inside)
  const int e0 = static_cast<int>((span + 0.3) / bin);
  auto look = [&](const std::vector<std::complex<int16_t>> &iq, int l, float *out) {
    const auto *p = iq.data() + static_cast<size_t>(l) * kN;
    for (int i = 0; i < kN; i++) x[i] = cf(p[i].real() * win[i], p[i].imag() * win[i]);
    hdz::fft1024(x.data());
    for (int c = 0; c < nc; c++) {
      float e = 0;
      for (int k = b0[c]; k < b1[c]; k++) e += std::norm(x[(k + kN) & (kN - 1)]);
      out[c] = e / (b1[c] - b0[c]) * ref;
    }
    beyond = 0;
    for (int k = e0; k < kN / 2; k++) beyond = std::max({beyond, std::norm(x[k]) * ref, std::norm(x[kN - k]) * ref});
  };
  std::vector<float> P(static_cast<size_t>(looks) * nc);
  std::vector<float> outside(looks);
  for (int l = 0; l < looks; l++) look(s.a, l, &P[static_cast<size_t>(l) * nc]), outside[l] = beyond;
  auto at = [&](int l, int c) { return P[static_cast<size_t>(l) * nc + c]; };
  const int looks_b = static_cast<int>(s.b.size() / kN);
  std::vector<double> mean_b(nc, 0.0);
  std::vector<float> B(static_cast<size_t>(looks_b) * nc);
  for (int l = 0; l < looks_b; l++) {
    look(s.b, l, &B[static_cast<size_t>(l) * nc]);
    for (int c = 0; c < nc; c++) mean_b[c] += B[static_cast<size_t>(l) * nc + c] / looks_b;
  }

  std::vector<float> mean(nc), peak(nc), med(nc), col(looks), low(nc);
  for (int c = 0; c < nc; c++) {
    col.resize(looks);
    double m = 0;
    float pk = 0;
    for (int l = 0; l < looks; l++) m += (col[l] = at(l, c)), pk = std::max(pk, col[l]);
    // the usual level: the median of stretches of 8 looks (0.2 ms, three picture lines: analog video moves about its
    // channel along each line, so a single look often misses it where it is)
    const int nb = looks / 8;
    for (int k = 0; k < nb; k++) {
      float e = 0;
      for (int l = 0; l < 8; l++) e += col[8 * k + l];
      col[k] = e / 8;
    }
    std::nth_element(col.begin(), col.begin() + nb / 2, col.begin() + nb);
    mean[c] = db(m / looks), peak[c] = db(pk), med[c] = db(col[nb / 2]);
  }
  // the chip's DC filter: the cells beside it stand in, for finding things (they are not kept)
  for (int c = 0; c < nc; c++)
    if (dc(c)) {
      int a = c, z = c;
      while (a > 0 && dc(a)) a--;
      while (z < nc - 1 && dc(z)) z++;
      med[c] = (med[a] + med[z]) / 2;
    }

  // ---- the noise: the quiet part of this step, unless most of the step is taken: then the band's
  std::vector<float> inner;  // (without the filter's slopes at 2.4 GHz)
  for (int c = 0; c < nc; c++)
    if (std::fabs(mhz(c) - cm) <= kSpan) inner.push_back(med[c]);
  float floor = quantile(inner, 0.2);
  {
    std::lock_guard<std::mutex> l(_m);
    const Grid &g = g24 ? _g24 : _g5;
    std::vector<float> all;
    for (float v : g.med)
      if (!std::isnan(v)) all.push_back(v);
    if (all.size() > 60) floor = std::min(floor, quantile(all, 0.15) + 6);
  }
  float floor_b = -99;
  if (looks_b) {
    std::vector<float> mb, c2(looks_b);
    for (int c = 0; c < nc; c++) {
      for (int l = 0; l < looks_b; l++) c2[l] = B[static_cast<size_t>(l) * nc + c];
      std::nth_element(c2.begin(), c2.begin() + looks_b / 2, c2.end());
      mb.push_back(db(c2[looks_b / 2]));
    }
    floor_b = quantile(mb, 0.2);
  }
  const int64_t now = ms();
  std::vector<Source> found;

  // ---- what is always there: runs of cells whose usual level is over the noise
  for (int c = 0; c < nc; c++) {  // smoothed: a lone tone does not join two humps
    float t[3] = {med[std::max(0, c - 1)], med[c], med[std::min(nc - 1, c + 1)]};
    std::sort(t, t + 3);
    low[c] = t[1];
  }
  std::vector<uint8_t> steady(nc, 0);
  std::vector<cf> iq;  // made once, when something needs a closer look
  auto as_float = [&]() -> std::vector<cf> & {
    if (iq.empty()) {
      iq.resize(std::min<size_t>(s.a.size(), 3600000));  // 90 ms: 60 to find the picture, 30 to watch it
      for (size_t i = 0; i < iq.size(); i++) iq[i] = cf(s.a[i].real(), s.a[i].imag());
    }
    return iq;
  };
  auto level_b = [&](int a, int z) {  // antenna 2, the same cells, over its own noise
    if (!looks_b) return -99.f;
    double p = 0;
    for (int c = a; c < z; c++) p += mean_b[c];
    return db(p / std::max(1, z - a)) - floor_b;
  };
  // A strong transmitter's skirts reach far, and two of them run together: a run too wide for one is taken again 3 dB
  // higher, until it falls into pieces that stand clear of where they parted. One that never does is noise.
  struct Run { int i, j; bool alone; };  // alone: a run of its own, not a piece of a wider one
  std::vector<Run> runs, todo;
  std::vector<float> todo_thr;
  auto split = [&](int from, int to, float thr_db, bool top_level) {
    for (int i = from; i < to;) {
      if (low[i] <= thr_db) {
        i++;
        continue;
      }
      int j = i;
      while (j < to && low[j] > thr_db) j++;
      const float pk = *std::max_element(low.begin() + i, low.begin() + j);
      if (top_level || pk > thr_db + 2) todo.push_back({i, j, top_level}), todo_thr.push_back(thr_db);
      i = j;
    }
  };
  split(0, nc, floor + 5, true);
  for (const auto &r : todo)
    for (int c = std::max(0, r.i - 1); c < std::min(nc, r.j + 1); c++) steady[c] = 1;
  for (size_t q = 0; q < todo.size(); q++) {
    const Run r = todo[q];
    if ((r.j - r.i) * kCell <= 24) {
      runs.push_back(r);
      continue;
    }
    const size_t before = todo.size();
    split(r.i, r.j, todo_thr[q] + 3, false);
    if (todo.size() == before) runs.push_back(r);  // flat: nothing stands out of it
  }
  for (const auto &r : runs) {
    const int i = r.i, j = r.j;
    const double lo = mhz(i) - kCell / 2, hi = mhz(j - 1) + kCell / 2, w = hi - lo;
    double sp = 0, sf = 0;
    for (int c = i; c < j; c++) {
      const double p = std::pow(10.0, low[c] / 10);
      sp += p, sf += p * mhz(c);
    }
    Source src;
    src.mhz = sf / sp, src.lo = lo, src.hi = hi;
    double on = 0;
    for (int c = i; c < j; c++) on += std::pow(10.0, mean[c] / 10);
    src.db = db(on / (j - i)) - floor;
    src.db_b = level_b(i, j);
    src.duty = 1;
    const bool cut = i == 0 || j == nc;  // runs off this step: the sweep half a step over has it whole
    if (cut && w < 24) continue;
    if (w < 3.5) {  // too wide for the tones below: a carrier that moves about a little
      bool centre = false;
      for (int c = i; c < j; c++) centre |= dc(c);
      if (!r.alone || w < 1 || centre || *std::max_element(low.begin() + i, low.begin() + j) < floor + 12) continue;
      src.kind = "tone";
      found.push_back(src);
      continue;
    }
    if (w <= 24) {  // (2.4 GHz video senders use the same signal)
      const auto v = kp::check_video(as_float().data(), as_float().size(), kFs, (src.mhz - cm) * 1e6);
      if (v.video) src.kind = "analog", src.detail = v.std_name;
      // HDZero fills its band evenly (analog heaps up around its carrier)
      const float mid = quantile(std::vector<float>(low.begin() + i, low.begin() + j), 0.5);
      int even = 0;
      for (int c = i; c < j; c++) even += std::fabs(low[c] - mid) < 4;
      if (src.kind.empty() && w >= 11 && !g24 && even > 0.7 * (j - i)) {
        const size_t n = std::min<size_t>(s.a.size(), 16 * 8192);
        auto smp = [&](size_t k) { return cf(s.a[k].real(), s.a[k].imag()); };
        const auto band = hdz::band_of(hdz::prefix_score(n, hdz::Band::Wide, smp), hdz::prefix_score(n, hdz::Band::Narrow, smp));
        if (band) src.kind = "hdzero", src.detail = hdz::band_name(*band);
      }
    }
    if (src.kind.empty()) src.kind = w > 24 ? "noise" : "steady";
    found.push_back(src);
  }
  // tones: one or two cells far over both sides (not the adapter's own centre)
  for (int c = 3; c + 3 < nc; c++) {
    if (dc(c) || steady[c]) continue;
    const float side = std::max(med[c - 3], med[c + 3]);
    if (med[c] < side + 12 || med[c] < med[c - 1] || med[c] <= med[c + 1]) continue;
    Source src;
    src.kind = "tone";
    src.mhz = mhz(c), src.lo = src.mhz - 0.5, src.hi = src.mhz + 0.5;
    src.db = med[c] - floor, src.db_b = level_b(c, c + 1), src.duty = 1;
    found.push_back(src);
    steady[c] = steady[c - 1] = steady[c + 1] = 1;
  }

  // ---- what comes and goes: looks where cells stand 8 dB over the noise
  const float thr = static_cast<float>(std::pow(10.0, (floor + 8) / 10));
  std::vector<float> occ(nc, 0.f);
  for (int l = 0; l < looks; l++)
    for (int c = 0; c < nc; c++) occ[c] += at(l, c) > thr;
  for (int c = 0; c < nc; c++) occ[c] /= looks;

  // Wi-Fi's symbols end in a copy of their start: how alike the samples `lag` apart are, in this channel's band only,
  // over the looks marked busy. ~0 for noise, 0.11..0.2 for 802.11a/n/ac at 3.2 us, 0.06..0.2 for ax at 12.8 us.
  auto symbol_timing = [&](const std::vector<uint8_t> &busy, double f_lo, double f_hi) {
    std::vector<int> at4;
    for (int l = 0; l + 4 <= looks;) {
      if (busy[l] && busy[l + 1] && busy[l + 2] && busy[l + 3]) at4.push_back(l), l += 4;
      else l++;
    }
    if (at4.empty()) return std::pair<double, double>{0, 0};
    constexpr int kM = 4096;
    std::vector<cf> y(kM);
    double r1 = 0, r2 = 0;
    int n = 0;
    const size_t step = std::max<size_t>(1, at4.size() / 24);
    const int k0 = static_cast<int>(std::ceil((f_lo - cm) * 1e6 / kFs * kM)), k1 = static_cast<int>(std::floor((f_hi - cm) * 1e6 / kFs * kM));
    for (size_t q = 0; q < at4.size(); q += step) {
      const auto *p = s.a.data() + static_cast<size_t>(at4[q]) * kN;
      for (int i = 0; i < kM; i++) y[i] = cf(p[i].real(), p[i].imag());
      kp::fft_inplace(y.data(), kM);
      std::complex<double> a{}, b{};
      double e = 0;
      for (int k = k0; k <= k1; k++) {
        const double pw = std::norm(y[(k + kM) & (kM - 1)]);
        e += pw;
        a += std::polar(pw, 2 * M_PI * k * 128 / kM);
        b += std::polar(pw, 2 * M_PI * k * 512 / kM);
      }
      if (e > 0) r1 += std::abs(a) / e, r2 += std::abs(b) / e, n++;
    }
    return n ? std::pair<double, double>{r1 / n, r2 / n} : std::pair<double, double>{0, 0};
  };
  auto is_ofdm = [](std::pair<double, double> r) { return r.first > 0.08 || r.second > 0.045; };
  auto burst_b = [&](int a, int z) {  // antenna 2 while it is on
    if (!looks_b) return -99.f;
    std::vector<float> v(looks_b);
    for (int l = 0; l < looks_b; l++) {
      double p = 0;
      for (int c = a; c < z; c++) p += B[static_cast<size_t>(l) * nc + c];
      v[l] = static_cast<float>(p / std::max(1, z - a));
    }
    double p = 0;
    int n = 0;
    for (float q : v)
      if (db(q) > floor_b + 6) p += q, n++;
    return n >= 3 ? db(p / n) - floor_b : -99.f;
  };

  std::vector<uint8_t> busy(looks);
  if (!g24) {
    static const std::vector<int> chans = wifi5();
    for (int ch : chans) {
      const double f = 5000 + 5 * ch;
      std::vector<int> cells;
      for (int c = 0; c < nc; c++)
        if (std::fabs(mhz(c) - f) < 8 && !steady[c] && !dc(c)) cells.push_back(c);
      if (cells.size() * kCell < 8) continue;  // (a channel over a step's edge: enough of it, or the next step has it)
      int n = 0;
      double p = 0;
      for (int l = 0; l < looks; l++) {
        size_t on = 0;
        float e = 0;
        for (int c : cells) on += at(l, c) > thr, e += at(l, c);
        busy[l] = on >= cells.size() * 0.9;
        if (busy[l]) n++, p += e / cells.size();
      }
      if (n < 5) continue;
      Source src;
      src.kind = "wifi", src.mhz = f, src.channel = ch, src.lo = f - 10, src.hi = f + 10;
      src.duty = static_cast<float>(n) / looks;
      src.db = db(p / n) - floor;
      src.db_b = burst_b(cells.front(), cells.back() + 1);
      const bool ofdm = is_ofdm(symbol_timing(busy, std::max(f - 8.3, cm - kSpan), std::min(f + 8.3, cm + kSpan)));
      if (ofdm) src.detail = "ofdm";
      else if (src.duty > 0.01f) src.kind = "bursts", src.channel = 0;
      else continue;
      found.push_back(src);
    }
  }
  float hop[96] = {};
  float hop_db = 0, hop_duty = 0;
  int hop_n = 0;
  if (g24) {
    // each look's runs of busy cells: short narrow ones (Bluetooth, radio control) and wide ones (Wi-Fi)
    struct Wide { double f; std::vector<uint8_t> on; double p = 0; int n = 0; };
    std::vector<Wide> wide;
    std::vector<uint8_t> any(looks, 0);
    double prev_f = 0;
    int prev_run = 0;
    double hop_p = 0;
    int hop_looks = 0;
    for (int l = 0; l < looks; l++) {
      double wf = 0, wp = 0;
      bool hopped = false;
      for (int i = 0; i < nc;) {
        if (at(l, i) <= thr || steady[i]) {
          i++;
          continue;
        }
        int j = i, gap = 0;
        float pk = 0;
        int e = i;
        for (; j < nc && gap <= 2 && !(steady[j] && !dc(j)); j++) {
          if (at(l, j) > thr) gap = 0, e = j + 1, pk = std::max(pk, at(l, j));
          else gap++;
        }
        int a = i, z = e;  // its width 15 dB under its own peak: a strong signal's skirts are not width
        while (a < z && at(l, a) < pk * 0.032f) a++;
        while (z > a && at(l, z - 1) < pk * 0.032f) z--;
        const double w = (z - a) * kCell;
        if (outside[l] > pk * 10) {
          // the skirt of something strong just past this step's edge
        } else if (w >= 8) {
          any[l] = 1;
          double f = (mhz(a) + mhz(z - 1)) / 2;
          if (a <= 1 && z < nc - 2 && w < 16) f = mhz(z - 1) + kCell / 2 - 8.3;  // over the step's edge: from the side that shows
          else if (z >= nc - 2 && a > 1 && w < 16) f = mhz(a) - kCell / 2 + 8.3;
          if (w > wp) wp = w, wf = f;
        } else if (w <= 3 && pk > thr * 2) {
          const int m = static_cast<int>(std::floor((mhz(a) + mhz(z - 1)) / 2 - 2400 + 0.5));
          if (m >= 0 && m < 96) hop[m] += 1;
          hop_p += pk, hopped = true;
          hop_n++;
        }
        i = std::max(e, i + 1);
      }
      hop_looks += hopped;
      if (wp > 0) {
        prev_run = std::fabs(wf - prev_f) < 1.6 ? prev_run + 1 : 1;
        prev_f = wf;
        if (prev_run >= 3) {
          Wide *w = nullptr;
          for (auto &q : wide)
            if (std::fabs(q.f - wf) < 3) w = &q;
          if (!w) wide.push_back({wf, std::vector<uint8_t>(looks, 0)}), w = &wide.back();
          w->on[l] = 1, w->n++;
          w->f += (wf - w->f) / std::min(w->n, 50);
          double p = 0;
          int k = 0;
          for (int c = 0; c < nc; c++)
            if (std::fabs(mhz(c) - w->f) < 7) p += at(l, c), k++;
          w->p += p / std::max(1, k);
        }
      } else {
        prev_run = 0;
      }
    }
    hop_duty = static_cast<float>(hop_looks) / looks;
    if (hop_n) hop_db = db(hop_p / hop_n) - floor;
    // a microwave oven: on for half of each mains cycle. The busy looks repeat at 20 (or 16.7) ms and oppose at half that.
    std::vector<float> env(looks);
    double em = 0;
    for (int l = 0; l < looks; l++) {
      int on = 0;
      for (int c = 0; c < nc; c++) on += !steady[c] && at(l, c) > thr;
      env[l] = on >= 4;
      em += env[l] / looks;
    }
    bool oven = false;
    if (em > 0.2 && em < 0.8) {
      auto corr = [&](double t_ms) {
        const int d = static_cast<int>(t_ms * 1e-3 * kFs / kN);
        double a = 0, v = 0;
        for (int l = 0; l + d < looks; l++) a += (env[l] - em) * (env[l + d] - em), v += (env[l] - em) * (env[l] - em);
        return v > 0 ? a / v : 0;
      };
      oven = (corr(20) > 0.6 && corr(10) < -0.4) || (corr(16.667) > 0.6 && corr(8.333) < -0.4);
    }
    if (oven) {
      Source src;
      src.kind = "microwave", src.mhz = 2450, src.lo = 2430, src.hi = 2475;
      src.duty = static_cast<float>(em);
      src.db = quantile(peak, 0.8) - floor;
      found.push_back(src);
      found.erase(std::remove_if(found.begin(), found.end(), [](const Source &q) { return q.kind != "analog" && q.kind != "microwave"; }), found.end());
      hop_n = 0;
      std::fill(std::begin(hop), std::end(hop), 0.f);
    } else {
      std::sort(wide.begin(), wide.end(), [](const Wide &a, const Wide &b) { return a.n > b.n; });
      std::vector<double> taken;
      for (auto &w : wide) {
        if (w.n < 4) continue;
        if (std::any_of(taken.begin(), taken.end(), [&](double f) { return std::fabs(f - w.f) < 9; })) continue;
        const int ch = std::clamp(static_cast<int>(std::lround((w.f - 2407) / 5)), 1, 13);
        const double f = 2407 + 5 * ch;
        const bool ofdm = is_ofdm(symbol_timing(w.on, std::max(w.f - 8.3, cm - span), std::min(w.f + 8.3, cm + span)));
        Source src;
        src.mhz = ofdm || std::fabs(w.f - f) < 2 ? f : w.f;
        src.lo = src.mhz - 10, src.hi = src.mhz + 10;
        src.duty = static_cast<float>(w.n) / looks, src.db = db(w.p / w.n) - floor;
        int a = 0, z = nc;
        while (a < nc - 1 && mhz(a) < w.f - 7) a++;
        while (z > a + 1 && mhz(z - 1) > w.f + 7) z--;
        src.db_b = burst_b(a, z);
        // (802.11b beacons have none of that timing: a burst this wide on a Wi-Fi channel is taken for Wi-Fi all the same)
        if (ofdm || std::fabs(w.f - f) < 2) src.kind = "wifi", src.channel = ch, src.detail = ofdm ? "ofdm" : "";
        else if (src.duty > 0.01f) src.kind = "bursts";
        else continue;
        taken.push_back(w.f);
        found.push_back(src);
      }
    }
  }
  // a strong Wi-Fi channel spills a little into the ones beside it: not another network
  std::vector<Source> keep;
  for (const auto &a : found) {
    const bool spill = (a.kind == "wifi" || a.kind == "bursts") && std::any_of(found.begin(), found.end(), [&](const Source &b) {
      return &a != &b && b.kind == "wifi" && std::fabs(a.mhz - b.mhz) < 45 && b.db > a.db + 16;
    });
    if (!spill) keep.push_back(a);
  }
  found.swap(keep);

  // ---- into the picture
  std::lock_guard<std::mutex> l(_m);
  if (_g5.mean.empty()) return;
  Grid &g = g24 ? _g24 : _g5;
  for (int c = 0; c < nc; c++) {
    const int k = c0 + c;
    if (dc(c) && !std::isnan(g.mean[k])) continue;  // another step has this one properly
    if (dc(c)) {  // first time here: the cells beside it, until the sweep half a step over
      int z = c;
      while (z < nc - 1 && dc(z)) z++;
      g.mean[k] = mean[z], g.peak[k] = peak[z], g.med[k] = med[c], g.occ[k] = occ[z];
      continue;
    }
    g.mean[k] = mean[c], g.peak[k] = peak[c], g.med[k] = med[c];
    g.occ[k] = std::isnan(g.occ[k]) ? occ[c] : g.occ[k] * 0.5f + occ[c] * 0.5f;
  }
  if (g24) {
    int distinct = 0;
    for (int m = 0; m < 96; m++) {
      if (std::fabs(2400 + m - cm) < span) _hop[m] = _hop[m] * 0.7f + hop[m];
      distinct += _hop[m] >= 2;
    }
    if (hop_n) _hop_db = std::max(_hop_db * 0.7f, hop_db), _hop_duty = std::max(_hop_duty * 0.7f, hop_duty);
    if (distinct >= 10) {
      Source src;
      src.kind = "hopping", src.mhz = 2441, src.lo = 2402, src.hi = 2480;
      src.db = _hop_db, src.duty = _hop_duty;
      found.push_back(src);
    } else {
      // Bluetooth low energy calls out on three fixed frequencies only
      const float adv = std::max({_hop[2], _hop[26], _hop[80]});
      if (adv >= 3 && distinct <= 6) {
        Source src;
        src.kind = "beacons", src.mhz = 2441, src.lo = 2402, src.hi = 2480;
        src.db = _hop_db, src.duty = _hop_duty;
        found.push_back(src);
      }
    }
  }
  for (auto &f : found) f.seen_ms = now, f.visits = 1;
  merge_locked(found, cm - span, cm + span);
  if (s.overload) _overload_ms = now, _overload_mhz = cm;
  _last_centre = cm;
  if (_checking && ++_done >= _total) _checking = false, _checked = true;
  _seq++;
}

void Analyser::merge_locked(const std::vector<Source> &found, double lo, double hi) {
  auto same = [](const Source &a, const Source &b) {
    if (a.kind == "hopping" || a.kind == "microwave" || a.kind == "beacons") return a.kind == b.kind;
    if (a.kind == "wifi" && b.kind == "wifi") return a.channel == b.channel;
    const bool va = a.kind == "analog" || a.kind == "hdzero" || a.kind == "steady", vb = b.kind == "analog" || b.kind == "hdzero" || b.kind == "steady";
    if (va && vb) return std::fabs(a.mhz - b.mhz) < 7;
    if (a.kind != b.kind) return false;
    if (a.kind == "noise") return a.lo < b.hi && b.lo < a.hi;
    return std::fabs(a.mhz - b.mhz) < (a.kind == "tone" ? 1.1 : 6);
  };
  std::vector<uint8_t> hit(_src.size(), 0);
  for (const auto &f : found) {
    size_t k = 0;
    while (k < _src.size() && !same(_src[k], f)) k++;
    if (k == _src.size()) {
      _src.push_back(f);
      hit.push_back(1);
      continue;
    }
    Source &s = _src[k];
    hit[k] = 1;
    const bool named = s.kind == "analog" || s.kind == "hdzero";
    if (!(named && f.kind == "steady")) {  // (a picture that is not made out this time is still that pilot's)
      s.kind = f.kind;
      if (!f.detail.empty()) s.detail = f.detail;
      s.mhz = f.mhz;
    }
    if (f.kind == "noise") s.lo = std::min(s.lo, f.lo), s.hi = std::max(s.hi, f.hi), s.mhz = (s.lo + s.hi) / 2;
    else s.lo = f.lo, s.hi = f.hi;
    s.db = std::max(f.db, s.db * 0.5f + f.db * 0.5f);
    if (f.db_b > -90) s.db_b = s.db_b > -90 ? s.db_b * 0.5f + f.db_b * 0.5f : f.db_b;
    s.duty = s.duty * 0.5f + f.duty * 0.5f;
    s.seen_ms = f.seen_ms;
    s.visits++, s.misses = 0;
  }
  // looked for here and not found three times: gone
  for (size_t k = 0; k < _src.size(); k++) {
    const bool wide = _src[k].hi - _src[k].lo > hi - lo;
    const double m = std::min(8.0, (_src[k].hi - _src[k].lo) / 2);
    if (!hit[k] && (wide ? _src[k].mhz > lo && _src[k].mhz < hi : _src[k].mhz - m > lo && _src[k].mhz + m < hi)) _src[k].misses++;
  }
  // the spill rule across steps: a weaker neighbour of a much stronger Wi-Fi channel
  const auto all = _src;
  _src.erase(std::remove_if(_src.begin(), _src.end(), [&](const Source &a) {
    if (a.misses >= 3) return true;
    if (a.kind != "wifi" && a.kind != "bursts") return false;
    return std::any_of(all.begin(), all.end(), [&](const Source &b) {
      if (b.kind != "wifi" || (a.kind == "wifi" && a.channel == b.channel)) return false;
      const double d = std::fabs(a.mhz - b.mhz);
      return (d < (a.kind == "bursts" ? 45 : 25) && b.db > a.db + 16) || (d < 9 && (a.kind == "bursts" || (a.mhz < 3000 && b.duty > a.duty)));
    });
  }), _src.end());
}

void Analyser::join(std::vector<std::complex<int16_t>> &v, size_t at) {
  for (size_t k = 0; k < kFade; k++) {
    const float g = 0.5f - 0.5f * std::cos(3.14159265f * (k + 0.5f) / kFade);
    auto scale = [&](std::complex<int16_t> &x) { x = {static_cast<int16_t>(std::lround(x.real() * g)), static_cast<int16_t>(std::lround(x.imag() * g))}; };
    if (at >= k + 1 && at - k - 1 < v.size()) scale(v[at - k - 1]);
    if (at + k < v.size()) scale(v[at + k]);
  }
}

std::vector<Analyser::Source> Analyser::sources() {
  std::lock_guard<std::mutex> l(_m);
  return _src;
}

std::string Analyser::json(uint64_t since) {
  std::lock_guard<std::mutex> l(_m);
  char b[360];
  static const char *bands[] = {"check", "fpv", "5g", "2g"};
  std::snprintf(b, sizeof b, "\"seq\":%llu,\"band\":\"%s\",\"checking\":%s,\"checked\":%s,\"done\":%zu,\"total\":%zu,\"mhz\":%.0f",
                static_cast<unsigned long long>(_seq), bands[static_cast<int>(_band)], _checking ? "true" : "false",
                _checked ? "true" : "false", _done, _total, _last_centre);
  std::string o = b;
  if (since == _seq || _g5.mean.empty()) return o;
  const int64_t now = ms();
  std::snprintf(b, sizeof b, ",\"overload_mhz\":%.0f", _overload_ms && now - _overload_ms < 20000 ? _overload_mhz : 0.0);
  o += b;
  auto arr = [&](const char *name, const std::vector<float> &v, const char *fmt) {
    o += std::string(",\"") + name + "\":[";
    for (size_t i = 0; i < v.size(); i++) {
      if (i) o += ',';
      if (std::isnan(v[i])) o += "null";
      else std::snprintf(b, sizeof b, fmt, v[i]), o += b;
    }
    o += ']';
  };
  auto grid = [&](const char *name, const Grid &g) {
    std::snprintf(b, sizeof b, ",\"%s\":{\"lo\":%.1f,\"cell\":%.2f", name, g.lo, kCell);
    o += b;
    arr("mean", g.mean, "%.1f"), arr("peak", g.peak, "%.1f"), arr("med", g.med, "%.1f"), arr("occ", g.occ, "%.3f");
    o += '}';
  };
  grid("g5", _g5), grid("g24", _g24);
  o += ",\"sources\":[";
  for (size_t i = 0; i < _src.size(); i++) {
    const auto &s = _src[i];
    std::snprintf(b, sizeof b, "%s{\"kind\":\"%s\",\"mhz\":%.1f,\"lo\":%.1f,\"hi\":%.1f,\"ch\":%d,\"db\":%.1f,\"db_b\":%.1f,\"duty\":%.4f,\"detail\":\"%s\",\"age_s\":%.0f}",
                  i ? "," : "", s.kind.c_str(), s.mhz, s.lo, s.hi, s.channel, s.db, s.db_b, s.duty, s.detail.c_str(), (now - s.seen_ms) / 1000.0);
    o += b;
  }
  return o + "]";
}

}  // namespace arx
