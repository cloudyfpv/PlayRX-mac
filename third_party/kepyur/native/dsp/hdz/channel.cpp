#include "channel.h"

#include <cmath>

#include "resample.h"

namespace hdz {

namespace {

constexpr int NC = 112;      // the comb's carriers, -444 + 8 n
constexpr int kCentre = 55;  // the one in the band's empty centre (carrier -4), which carries nothing

// Carriers either side of the DC its filter is taken out of (AdapterDc::undo), pilots and gains alike. Farther out the
// filter turns a carrier by under q / 64, about 1.5 degrees at the measured corner in the narrow band (1.7 carriers;
// 1.1 in the wide), and changes too little from one comb carrier to the next to be lost between the pilots: there the
// channel estimate has it, as it has the channel.
constexpr float kReach = 64;

// The comb carrier within 1.5 carriers of the adapter's DC at carrier dc, or -1. The filter has taken most of it
// (AdapterDc), and what is left of it is turned by up to 90 degrees.
int dc_comb(float dc) {
  const int n = int(std::lround((dc + 444) / 8));
  return n >= 0 && n < NC && std::abs(float(-444 + 8 * n) - dc) <= 1.5f ? n : -1;
}

// The channel between the pilots, and the pilots' noise out of it: each carrier from the kTaps comb carriers around
// it, by the weights that leave the least squared error for a channel whose echoes lie anywhere within kDelay samples
// of its mean delay (which is taken out first), with noise of kNoise of its power on each pilot. Going straight from
// one comb carrier to the next instead keeps all of each pilot's noise and cuts the corner of every notch.
struct Fit {
  static constexpr int kTaps = 8, kBefore = 3;  // comb carriers a carrier is taken from; those of them before its gap's
  static constexpr double kDelay = 16;          // (the prefix has 32)
  static constexpr double kNoise = 0.03;
  // [the gap's place among the comb carriers it is taken from (the band's ends have fewer on one side)]
  // [comb carrier][carrier of the gap]
  float w[kTaps][kTaps][8];

  Fit() {
    // how alike the channel is `d` comb carriers apart: the mean of exp(i 2 pi 8 d t / 1024) over |t| <= kDelay
    const auto alike = [](double d) {
      const double x = 2 * M_PI * 8 * kDelay / 1024 * d;
      return x == 0 ? 1.0 : std::sin(x) / x;
    };
    for (int at = 0; at < kTaps; at++)
      for (int c = 0; c < 8; c++) {
        double m[kTaps][kTaps + 1];  // (the pilots' covariance | their covariance with the carrier), solved in place
        for (int i = 0; i < kTaps; i++) {
          for (int j = 0; j < kTaps; j++) m[i][j] = alike(i - j) + (i == j ? kNoise : 0);
          m[i][kTaps] = alike(i - at - c / 8.0);
        }
        for (int i = 0; i < kTaps; i++)
          for (int r = 0; r < kTaps; r++) {
            const double f = r == i ? 0 : m[r][i] / m[i][i];  // (positive definite: no pivoting)
            for (int j = i; j <= kTaps; j++) m[r][j] -= f * m[i][j];
          }
        double sum = 0;
        for (int i = 0; i < kTaps; i++) sum += m[i][kTaps] /= m[i][i];
        // (to a sum of 1: a channel of one path keeps its size, by which the cells' levels are told)
        for (int i = 0; i < kTaps; i++) w[at][i][c] = float(m[i][kTaps] / sum);
      }
  }
};
const Fit FIT;

}  // namespace

void channel_gain(std::span<const PilotSymbol> symbols, AdapterDc dc, Channel &out) {
  // the pilots summed, by quarter of the comb: a symbol has one quarter's
  float sum_re[4][NC / 4] = {}, sum_im[4][NC / 4] = {};
  int count[4] = {};
  for (const PilotSymbol &s : symbols) {
    for (int i = 0; i < NC / 4; i++) {
      const std::complex<float> p = s.band[8 * (s.ph + 4 * i)];
      sum_re[s.ph][i] += p.real(), sum_im[s.ph][i] += p.imag();
    }
    count[s.ph]++;
  }
  if (!((count[0] || count[2]) && (count[1] || count[3]))) {  // no two comb carriers next to each other
    std::fill(std::begin(out.a2), std::end(out.a2), 0.0f), out.power = 0;
    return;
  }
  // the channel on the comb: the pilots' means, their signs and the DC filter taken off them, so that what lies between
  // them is smooth where the filter is not
  float re[NC], im[NC];
  for (int n = 0; n < NC; n++) {
    const float c = float(-444 + 8 * n), u = std::abs(c - dc.at) <= kReach ? dc.undo(c) : 0.0f;
    const float k = count[n % 4] ? kPilotSign[size_t(8 * n)] / float(count[n % 4]) : 0.0f;
    const float r = sum_re[n % 4][n / 4] * k, i = sum_im[n % 4][n / 4] * k;
    re[n] = r - i * u, im[n] = i + r * u;
  }
  // its mean turn from one comb carrier to the next, its mean delay against the FFT's window, taken out
  float tr = 0, ti = 0;
  for (int n = 1; n < NC; n++) tr += re[n] * re[n - 1] + im[n] * im[n - 1], ti += im[n] * re[n - 1] - re[n] * im[n - 1];
  float turn_re[Channel::N], turn_im[Channel::N];
  ramp(turn_re, turn_im, Channel::N, 0, std::atan2(ti, tr) / 8);
  for (int n = 0; n < NC; n++) {
    const float cr = turn_re[8 * n], ci = turn_im[8 * n], r = re[n] * cr + im[n] * ci, i = im[n] * cr - re[n] * ci;
    re[n] = r, im[n] = i;
  }
  // the comb carriers that say nothing, on the line between those either side of them that do: the empty centre's, the
  // one at the DC, and those whose symbols were not received
  const int at_dc = dc_comb(dc.at);
  const auto silent = [&](int n) { return n == kCentre || n == at_dc || !count[n % 4]; };
  for (int n = 0, last = -1; n < NC; n++) {  // last: the one before that said something
    if (!silent(n)) {
      last = n;
      continue;
    }
    int next = n + 1;
    while (next < NC && silent(next)) next++;
    const int a = last >= 0 ? last : next, b = next < NC ? next : last;
    const float f = a == b ? 0.0f : float(n - a) / float(b - a);
    re[n] = re[a] + (re[b] - re[a]) * f, im[n] = im[a] + (im[b] - im[a]) * f;
  }

  // every carrier from the comb carriers around it, the mean delay put back, and its gain
  float power = 0;
  for (int n = 0; n < NC; n++) {
    const int first = std::clamp(n - Fit::kBefore, 0, NC - Fit::kTaps);
    const auto &w = FIT.w[n - first];
    const float *const hr = &re[first], *const hi = &im[first];
    float *const g_re = &out.g_re[8 * n], *const g_im = &out.g_im[8 * n], *const a2 = &out.a2[8 * n];
    const float *const pr = &turn_re[8 * n], *const pi = &turn_im[8 * n];
    for (int c = 0; c < 8; c++) {
      const float r = w[0][c] * hr[0] + w[1][c] * hr[1] + w[2][c] * hr[2] + w[3][c] * hr[3] +
                      w[4][c] * hr[4] + w[5][c] * hr[5] + w[6][c] * hr[6] + w[7][c] * hr[7];
      const float i = w[0][c] * hi[0] + w[1][c] * hi[1] + w[2][c] * hi[2] + w[3][c] * hi[3] +
                      w[4][c] * hi[4] + w[5][c] * hi[5] + w[6][c] * hi[6] + w[7][c] * hi[7];
      const float size2 = r * r + i * i, k = kPilotSize / (size2 + 1e-30f);
      g_re[c] = (r * pr[c] - i * pi[c]) * k, g_im[c] = -(r * pi[c] + i * pr[c]) * k, a2[c] = size2;
    }
    power += a2[0];
  }
  out.power = power / NC;
  // the DC filter taken out of the carriers within kReach of the DC: times 1 / H
  if (dc.q > 0) {
    const int j0 = std::max(0, int(std::ceil(dc.at + 444 - kReach))), j1 = std::min(Channel::N - 1, int(dc.at + 444 + kReach));
    for (int j = j0; j <= j1; j++) {
      const float u = dc.undo(float(j - 444)), gr = out.g_re[j], gi = out.g_im[j];
      out.g_re[j] = gr - gi * u, out.g_im[j] = gi + gr * u;
    }
  }
}

}  // namespace hdz
