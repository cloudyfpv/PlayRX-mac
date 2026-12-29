// Made-up interference for the signal analyser's tests: Wi-Fi (20 MHz OFDM bursts with 802.11a's timing), Bluetooth
// (a hop every 625 us) and a microwave oven, added to 40 MS/s samples. Used by the simulator (ARX_SIM_ROOM) and
// tools/analyse_test.cpp.
#pragma once
#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdint>
#include <map>
#include <random>
#include <vector>

namespace arx::sim {

struct RoomItem {
  enum Kind { Wifi, Wifi11b, Bluetooth, Microwave, Tone } kind;
  double mhz;      // centre (Bluetooth: any)
  double amp;      // rms, in sample units
  double duty;     // Wi-Fi: 0 = beacons only (one every 102.4 ms), else the share of the time it is sending
};

class Room {
public:
  explicit Room(std::vector<RoomItem> items) : _items(std::move(items)) {
    std::mt19937 g(5);
    // 802.11b at 1 Mbit/s: the 11-chip Barker code, each bit one turn of it
    static const int barker[11] = {1, -1, 1, 1, -1, 1, 1, 1, -1, -1, -1};
    float d = 1, lp = 0;
    for (int bit = 0; bit < 20000; bit++) {
      if (g() & 1) d = -d;
      for (int n = 0; n < 40; n++) {
        lp += 0.75f * (d * barker[std::min(10, n * 11 / 40)] - lp);
        _dsss.push_back(lp);
      }
    }
  }
  // Adds the room to `n` samples from time t0 (s) as heard around centre_mhz.
  void add(std::complex<float> *x, size_t n, double t0, double centre_mhz) const {
    constexpr double fs = 40e6;
    for (size_t k = 0; k < _items.size(); k++) {
      const auto &it = _items[k];
      const double off = it.mhz - centre_mhz;
      if (it.kind == RoomItem::Bluetooth) {
        for (size_t i = 0; i < n;) {
          const double t = t0 + i / fs;
          const uint64_t slot = static_cast<uint64_t>(t / 625e-6);
          const double in = t - slot * 625e-6;
          const size_t left = std::min(n - i, static_cast<size_t>(std::max(1.0, (625e-6 - in) * fs)));
          const uint32_t h = static_cast<uint32_t>((slot * 2654435761u) >> 7) ^ static_cast<uint32_t>(slot * 40503u);
          const double f = 2402 + h % 79 - centre_mhz;
          if (std::fabs(f) < 19.5 && in < 366e-6)
            for (size_t j = 0; j < left; j++) {
              const double tt = in + j / fs;
              if (tt > 366e-6) break;
              const int bit = ((h >> (static_cast<int>(tt * 1e6) % 24)) & 1) ? 1 : -1;
              x[i + j] += std::polar(static_cast<float>(it.amp), static_cast<float>(2 * M_PI * (f * 1e6 + bit * 160e3) * tt));
            }
          i += left;
        }
        continue;
      }
      if (std::fabs(off) > 28) continue;
      const std::complex<double> rot = std::polar(1.0, 2 * M_PI * off * 1e6 / fs);
      std::complex<double> lo = std::polar(1.0, 2 * M_PI * std::fmod(off * 1e6 * t0, 1.0));
      if (std::fabs(off) > 14 && (it.kind == RoomItem::Wifi11b || (it.kind == RoomItem::Tone && std::fabs(off) > 19.5))) continue;
      const std::vector<std::complex<float>> *w20 = it.kind == RoomItem::Wifi ? &ofdm(off) : nullptr;
      const uint64_t s0 = static_cast<uint64_t>(std::llround(t0 * fs));
      for (size_t i = 0; i < n; i++, lo *= rot) {
        const uint64_t s = s0 + i;
        std::complex<float> v{};
        switch (it.kind) {
        case RoomItem::Wifi:
        case RoomItem::Wifi11b: {
          const uint64_t beacon = (s + k * 700001) % 4096000;  // 102.4 ms
          const bool b11 = it.kind == RoomItem::Wifi11b;
          bool on = beacon < (b11 ? 80000u : 16000u);
          if (!on && it.duty > 0) {
            const uint64_t frame = (s + k * 31337) / 60000;  // 1.5 ms frames, on by chance
            const uint32_t h = static_cast<uint32_t>(frame * 2654435761u) ^ static_cast<uint32_t>(k * 977);
            on = (h >> 8) % 1000 < it.duty * 1000 && (s + k * 31337) % 60000 < 56000;
          }
          if (on) v = b11 ? std::complex<float>(_dsss[s % _dsss.size()], 0) : (*w20)[s % w20->size()];
          break;
        }
        case RoomItem::Microwave: {
          const double ph = std::fmod(s / fs, 0.02);
          if (ph < 0.01) {  // half of each 50 Hz cycle: a tone swinging over ~20 MHz, with hash on it
            const double w = 8e6 * std::sin(2 * M_PI * 23e3 * ph) + 4e6 * std::sin(2 * M_PI * 151e3 * ph);
            _mw += 2 * M_PI * w / fs;
            if (std::fabs(w / 1e6 + off) < 19.7) v = std::polar(1.f, static_cast<float>(std::fmod(_mw, 2 * M_PI)));
          }
          break;
        }
        case RoomItem::Tone: v = 1; break;
        default: break;
        }
        x[i] += v * static_cast<float>(it.amp) * std::complex<float>(lo);
      }
    }
  }

private:
  std::vector<RoomItem> _items;
  mutable std::map<int, std::vector<std::complex<float>>> _ofdm;
  std::vector<float> _dsss;
  mutable double _mw = 0;
  // 5 ms of Wi-Fi symbols: 64 carriers over 20 MHz (52 used), 3.2 us + 0.8 us copied from the end; here at 40 MS/s.
  // Only the carriers inside the band around this offset, as the adapter's filter leaves them.
  const std::vector<std::complex<float>> &ofdm(double off) const {
    auto &v = _ofdm[static_cast<int>(std::lround(off * 10))];
    if (!v.empty()) return v;
    std::mt19937 g(5);
    while (v.size() < 200000) {
      std::complex<float> sym[128] = {};
      for (int k = -26; k <= 26; k++) {
        const std::complex<float> c((g() & 1) ? 1.f : -1.f, (g() & 1) ? 1.f : -1.f);
        if (!k || std::fabs(k * 0.3125 + off) > 19.7) continue;
        for (int n = 0; n < 128; n++) sym[n] += c * std::polar(1.f, static_cast<float>(2 * M_PI * k * n / 128));
      }
      for (int n = 96; n < 128; n++) v.push_back(sym[n] / 10.2f);
      for (int n = 0; n < 128; n++) v.push_back(sym[n] / 10.2f);
    }
    return v;
  }
};

}  // namespace arx::sim
