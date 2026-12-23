#include "hdz_repair.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace kp {

namespace {
constexpr int kLumaStep = 22, kColourStep = 18;  // levels a side must differ by, on average, to count as broken off
constexpr int kFill = 40;                        // a side this far off, all round: filled in where the last picture does not fit
constexpr int kMost = 20;                        // frames in a row a block may be repaired: something real shows then

struct Yc { int y, cb, cr; };
inline Yc yc(const uint8_t *p) {
  const int y = (77 * p[0] + 150 * p[1] + 29 * p[2]) >> 8;
  return {y, ((p[2] - y) * 144) >> 8, ((p[0] - y) * 183) >> 8};
}
inline int apart(const uint8_t *a, const uint8_t *b, bool colour) {
  const Yc p = yc(a), q = yc(b);
  return colour ? std::max(std::abs(p.cb - q.cb), std::abs(p.cr - q.cr)) : std::abs(p.y - q.y);
}
}  // namespace

// The block at (bx, by), bw x 8 pixels. `in`: the picture its pixels come from (this one, or the last); the
// neighbours' are always this one's. A side at the picture's edge, or not drawn yet, does not count.
void BlockRepair::block(uint8_t *px, int bx, int by, int bw, int row0, int row1, bool colour) {
  (void)row0;
  const size_t st = size_t(_w) * 4;
  const int x0 = bx * bw, y0 = by * 8, step = colour ? kColourStep : kLumaStep;
  const auto sides = [&](const uint8_t *in, int *d) {
    int n = 0;
    const auto run = [&](const uint8_t *a, const uint8_t *b, size_t by_step, int len) {
      int s = 0;
      for (int i = 0; i < len; i++) s += apart(a + i * by_step, b + i * by_step, colour);
      d[n++] = s / len;
    };
    const uint8_t *me = in + y0 * st + size_t(x0) * 4, *now = px + y0 * st + size_t(x0) * 4;
    if (x0 > 0) run(me, now - 4, st, 8);
    if (x0 + bw < _w) run(me + (bw - 1) * 4, now + bw * 4, st, 8);
    if (by > 0) run(me, now - st, 4, bw);
    if (by + 1 < row1 && y0 + 8 < _h) run(me + 7 * st, now + 8 * st, 4, bw);
    return n;
  };
  uint8_t &age = _age[colour][size_t(by) * (_w / bw) + bx];
  int d[4], e[4];
  const int n = sides(px, d);
  int broken = 0;
  for (int i = 0; i < n; i++) broken += d[i] > step;
  if (n < 3 || broken < 3 || age >= kMost) { age = 0; return; }
  sides(_before.data(), e);
  // the best three sides of each: one neighbour may be a wrong block itself
  std::sort(d, d + n), std::sort(e, e + n);
  const int was = e[0] + e[1] + e[2], is = d[n - 3] + d[n - 2] + d[n - 1];
  const uint8_t *from = _before.data();
  uint8_t fill[8 * 16 * 4];
  if (2 * was > is || e[1] > step) {
    // the picture moved on: filled in from the pixels around it, but only a block that stands out on every side
    if (n < 4 || d[0] < kFill) { age = 0; return; }
    const uint8_t *now = px + y0 * st + size_t(x0) * 4;
    for (int y = 0; y < 8; y++)
      for (int x = 0; x < bw; x++)
        for (int c = 0; c < 3; c++) {
          const int l = now[y * st - 4 + c], r = now[y * st + bw * 4 + c], u = now[x * 4 + c - ptrdiff_t(st)], b = now[8 * st + x * 4 + c];
          const int wl = bw - x, wr = x + 1, wu = 8 - y, wb = y + 1;
          fill[(y * bw + x) * 4 + c] = uint8_t(((l * wl + r * wr) / (bw + 1) + (u * wu + b * wb) / 9) / 2);
        }
    from = nullptr;
  }
  age++, _repaired++;
  for (int y = 0; y < 8; y++) {
    uint8_t *o = px + (y0 + y) * st + size_t(x0) * 4;
    const uint8_t *b = from ? from + (y0 + y) * st + size_t(x0) * 4 : fill + size_t(y) * bw * 4;
    if (!colour) {  // its brightness; the colour as it came (coded apart)
      for (int x = 0; x < bw; x++) {
        const int dy = yc(b + 4 * x).y - yc(o + 4 * x).y;
        for (int c = 0; c < 3; c++) o[4 * x + c] = uint8_t(std::clamp(o[4 * x + c] + dy, 0, 255));
      }
    } else {
      for (int x = 0; x < bw; x++) {
        const int dy = yc(o + 4 * x).y - yc(b + 4 * x).y;
        for (int c = 0; c < 3; c++) o[4 * x + c] = uint8_t(std::clamp(b[4 * x + c] + dy, 0, 255));
      }
    }
  }
}

void BlockRepair::rows(uint8_t *px, int w, int h, int row0, int row1) {
  const size_t st = size_t(w) * 4;
  if (w != _w || h != _h) {
    _w = w, _h = h;
    _before.assign(st * h, 0);
    std::memcpy(_before.data() + st * 8 * row0, px + st * 8 * row0, st * 8 * (row1 - row0));
    _age[0].assign(size_t(w / 8) * (h / 8), kMost), _age[1].assign(size_t(w / 16) * (h / 8), kMost);
    return;
  }
  for (int r = row0; r < row1; r++) {
    for (int b = 0; b < w / 16; b++) block(px, b, r, 16, row0, row1, true);
    for (int b = 0; b < w / 8; b++) block(px, b, r, 8, row0, row1, false);
  }
  std::memcpy(_before.data() + st * 8 * row0, px + st * 8 * row0, st * 8 * (row1 - row0));
}

}  // namespace kp
