// Two antennas combined carrier by carrier (FrontEnd::equalize_symbol with two antennas): each equalized by its own
// channel, then the two averaged, each weighted by its signal over its noise there (|h|^2 / noise: maximal-ratio
// combining).
//
// The weights are worked out with the gains, once per pilot cycle, and kept in them (weigh): each antenna's gain times
// its weight's share q / (q0 + q1), q = |h|^2 / noise. A symbol is then two multiplies and a sum per carrier
// (symbol). The noise is a running mean of 64 symbols and the gains are a cycle's anyway, so a cycle's weights are as
// good as a symbol's own (the same PSNR against a known picture), for a divide per carrier less.
#pragma once
#include <algorithm>

#include "channel.h"

namespace hdz {

// (Both functions are FrontEnd::equalize_symbol's own code, inlined there as it was written there.)
struct Mrc {
  // The weights from the gains just worked out (antenna x's channel: ch[x], its a2 0 where it has none) and each
  // antenna's noise (its power on the empty carriers, a running mean)
  [[gnu::always_inline]] void weigh(const Channel ch[2], const float noise[2]) {
    // an antenna without noise (a dead input: all zeros) has no signal either and its weight is 0 x a large number
    const float n0 = noise[0], n1 = noise[1], big = 1e9f / (std::max(n0, n1) + 1e-30f);
    const float w0 = n0 > 0 ? std::min(1 / n0, big) : big, w1 = n1 > 0 ? std::min(1 / n1, big) : big;
    for (int j = 0; j < Channel::N; j++) {
      const float q0 = ch[0].a2[j] * w0, q1 = ch[1].a2[j] * w1, inv = 1 / (q0 + q1 + 1e-30f);
      const float k0 = q0 * inv, k1 = q1 * inv;
      g_re[0][j] = ch[0].g_re[j] * k0, g_im[0][j] = ch[0].g_im[j] * k0;
      g_re[1][j] = ch[1].g_re[j] * k1, g_im[1][j] = ch[1].g_im[j] * k1;
    }
  }

  // One symbol: the antennas' carriers x0 and x1 (nb of them, real and imaginary parts in turn) combined into o.
  [[gnu::always_inline]] void symbol(const float *x0, const float *x1, int nb, float *o) const {
    for (int j = 0; j < nb; j++) {
      const float ar = x0[2 * j], ai = x0[2 * j + 1], br = x1[2 * j], bi = x1[2 * j + 1];
      o[2 * j] = ar * g_re[0][j] - ai * g_im[0][j] + br * g_re[1][j] - bi * g_im[1][j];
      o[2 * j + 1] = ar * g_im[0][j] + ai * g_re[0][j] + br * g_im[1][j] + bi * g_re[1][j];
    }
  }

  float g_re[2][Channel::N], g_im[2][Channel::N];  // each antenna's gain times its share of the weights, q / (q0 + q1)
};

}  // namespace hdz
