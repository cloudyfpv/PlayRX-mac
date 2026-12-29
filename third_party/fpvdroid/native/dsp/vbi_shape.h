// Play RX (GPL-2.0), not part of fpvDROID: the camera's widescreen signal, as in Play RX's own decoder.
//
// A camera sending a 16:9 picture squeezed into the 4:3 frame can say so on a line above the picture: PAL WSS
// (EN 300 294, line 23: run-in + start code at 5 MHz elements from ~11 us, then biphase bits; bits 0-3 = 1110 is
// "16:9 full format") or NTSC ID-1 (IEC 61880, line 20: reference bits 1 0 at fsc/8 from ~11.2 us, then 20 bits; bit 1
// = 16:9, bit 2 = letterbox, bits 15-20 a CRC-6). The few lines around the first picture line are tried once per field
// (timing searched +-1.5 us). Noise and picture detail pass ID-1's short check by luck now and then, so its bits have
// to be clean (two levels, at the right heights), and the same whole message has to come kAlike times: that sets the
// shape, ~3 s without it clears it.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

#include "rings.h"
#include "sync_levels.h"

namespace kp {

class VbiShape {
public:
  int shape() const { return _shape; }  // -1 none heard, 0 4:3, 1 16:9 (squeezed into the 4:3 picture)
  void field(uint64_t fields) {
    if (fields - _heard > 150) _shape = -1, _run = 0;  // ~3 s unheard
  }
  bool done(uint64_t fields) const { return _done == fields; }  // heard in this field already

  // The line that began at sample ls, k lines after the first picture line. sign, l: the signal's way up and its levels.
  void line(const SampleRings &R, double ls, int k, bool pal, double fs, float sign, const LevelPair &l, uint64_t fields) {
    const double us = 1e-6 * fs;
    const float yscale = 1.f / (2.5f * (l.blank - l.tip));
    const auto y_at = [&](double t_us, float &y) {
      const double p = ls + t_us * us;
      const int64_t i0 = static_cast<int64_t>(p);
      if (i0 < 0 || !R.has(i0, i0 + 1, 8)) return false;
      const float f = static_cast<float>(p - i0), v0 = R.luma[i0 & R.mask], v1 = R.luma[(i0 + 1) & R.mask];
      y = (sign * (v0 + (v1 - v0) * f) - l.blank) * yscale;
      return true;
    };
    int result = -1;
    unsigned msg = 0;  // the whole message, and the line it was on
    if (pal) {
      static const char *kHead = "11111000111000111000111000111" "000111100011110000011111";  // run-in, start code
      constexpr int kN = 53 + 4 * 6;
      float e[kN];
      int best = -1;
      double best_off = 0;
      for (double off = -1.5; off <= 1.5; off += 0.05) {
        float lo = 1e9f, hi = -1e9f;
        bool ok = true;
        for (int i = 0; i < kN && ok; i++) ok = y_at(11.0 + off + (i + 0.5) * 0.2, e[i]), lo = std::min(lo, e[i]), hi = std::max(hi, e[i]);
        if (!ok || hi - lo < 0.3f) continue;
        const float th = 0.5f * (lo + hi);
        int m = 0;
        for (int i = 0; i < 53; i++) m += (e[i] > th) == (kHead[i] == '1');
        if (m > best) best = m, best_off = off;
      }
      if (best >= 50) {
        float lo = 1e9f, hi = -1e9f;
        for (int i = 0; i < kN; i++) y_at(11.0 + best_off + (i + 0.5) * 0.2, e[i]), lo = std::min(lo, e[i]), hi = std::max(hi, e[i]);
        int bits[4], ones = 0;
        bool clear = true;
        for (int b = 0; b < 4; b++) {
          const float *q = e + 53 + 6 * b, s1 = q[0] + q[1] + q[2], s2 = q[3] + q[4] + q[5];
          bits[b] = s1 > s2;  // biphase: 1 = 111000, 0 = 000111
          ones += bits[b];
          clear = clear && std::fabs(s1 - s2) > 0.9f * (hi - lo);
        }
        for (int b = 0; b < 4; b++) msg = msg << 1 | static_cast<unsigned>(bits[b]);
        if (clear && ones % 2 == 1) result = bits[0] && bits[1] && bits[2] && !bits[3] ? 1 : 0;  // odd parity
      }
    } else {
      const double Tb = 8.0 / (315.0 / 88.0);  // us per bit (fsc / 8)
      constexpr int kN = 22;
      float e[kN];
      for (double off = -1.5; off <= 1.5 && result < 0; off += 0.1) {
        float lo = 1e9f, hi = -1e9f;
        bool ok = true;
        for (int i = 0; i < kN && ok; i++) {
          e[i] = 0;
          for (int j = 0; j < 7 && ok; j++) {  // the mean over the middle of the bit
            float y = 0;
            ok = y_at(11.2 + off + (i + 0.2 + 0.1 * j) * Tb, y), e[i] += y / 7;
          }
          lo = std::min(lo, e[i]), hi = std::max(hi, e[i]);
        }
        if (!ok || hi - lo < 0.3f) continue;
        const float th = 0.5f * (lo + hi);
        int bit[kN], ones = 0;
        float m1 = 0, m0 = 0;
        for (int i = 0; i < kN; i++) bit[i] = e[i] > th, ones += bit[i], (bit[i] ? m1 : m0) += e[i];
        m1 /= ones, m0 /= kN - ones;  // (both levels are there: hi > th > lo)
        if (std::fabs(m0) > 0.2f || m1 < 0.4f || m1 > 1.1f) continue;  // blanking and 70 IRE
        bool clean = true;
        for (int i = 0; i < kN && clean; i++) clean = std::fabs(e[i] - (bit[i] ? m1 : m0)) < 0.3f * (m1 - m0);
        if (!clean) continue;
        if (!bit[0] || bit[1]) continue;  // reference 1 0
        unsigned crc = 0x3f;              // CRC-6, x^6 + x + 1, preset to ones, over bits 1-14
        for (int i = 2; i < 16; i++) {
          const unsigned fb = ((crc >> 5) & 1u) ^ static_cast<unsigned>(bit[i]);
          crc = (crc << 1) & 0x3fu;
          if (fb) crc ^= 0x03u;
        }
        unsigned got = 0;
        for (int i = 16; i < 22; i++) got = got << 1 | static_cast<unsigned>(bit[i]);
        for (int i = 2; i < 22; i++) msg = msg << 1 | static_cast<unsigned>(bit[i]);
        if (got == crc) result = bit[2] && !bit[3] ? 1 : 0;  // 16:9, not letterboxed
      }
    }
    if (result < 0) return;
    const int64_t cand = static_cast<int64_t>(msg) << 4 | (k + 8);
    if (cand == _cand) {
      _done = _heard = fields;
      _run = std::min(_run + 1, 2 * kAlike);
      if (_run >= kAlike) _shape = result;
    } else if (--_run <= 0) {
      _cand = cand, _run = 1;
    }
  }

private:
  static constexpr int kAlike = 6;
  int _shape = -1, _run = 0;
  int64_t _cand = -1;
  uint64_t _done = ~0ull, _heard = 0;
};

}  // namespace kp
