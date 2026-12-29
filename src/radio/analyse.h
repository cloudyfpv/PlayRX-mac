// The signal analyser (the Analyser page): sweeps the bands an adapter can hear and works out what is on them.
//
// Radio hands it one capture per step (both antennas, 40 MS/s, ~0.1 s, always at the same fixed gain so that every step
// is on one scale). From each it keeps, per half MHz: the average, the peak and the usual (median) level and how much of
// the time something is there; and a list of the transmitters it recognises:
//   analog video   a steady hump with picture sync in it       HDZero   its OFDM symbols' own timing
//   Wi-Fi          bursts filling a Wi-Fi channel, with Wi-Fi's symbol timing (802.11a/n/ac: 3.2 us, ax/be: 12.8 us)
//   hopping        short, ~1 MHz wide bursts all over 2.4 GHz: Bluetooth, or a radio control link (they look alike)
//   microwave      2.4 GHz on and off with the mains (50 or 60 times a second)
//   tone / steady / bursts / noise: something is there, but not one of the above
// What to do about it is the page's business (web/app.js).
#pragma once
#include <complex>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace arx {

class Analyser {
public:
  enum class Band { Check, Fpv, All5, G24 };  // Check: everything once, then on with Fpv
  static Band band_of(const std::string &s);
  static constexpr double kFs = 40e6;
  static constexpr double kGainDb = 30;       // every step at this gain (less only where something overloads the adapter)
  static constexpr size_t kCapture = 4400000;   // samples per step: 110 ms, so a Wi-Fi beacon (every 102.4 ms) is in it
  static constexpr size_t kCaptureB = 1100000;  // of the second antenna

  struct Step {
    double centre_hz = 0;
    double gain_db = kGainDb;
    bool overload = false;  // still clipping at the lowest gain tried
    std::vector<std::complex<int16_t>> a, b;
  };

  // Samples were lost at v[at]: fades out and in there, so the jump does not splash over the whole band
  static void join(std::vector<std::complex<int16_t>> &v, size_t at);
  static constexpr size_t kFade = 64;

  void start(Band b);     // from the beginning (what was found is forgotten)
  void set_band(Band b);  // carry on, sweeping this now
  double next_centre();   // Hz: the next step
  void add(const Step &s);
  // since: the seq the caller has already ("" back when there is nothing newer)
  std::string json(uint64_t since = 0);

  // For tests
  struct Source {
    std::string kind;
    double mhz = 0, lo = 0, hi = 0;  // centre and extent
    int channel = 0;                 // Wi-Fi channel
    float db = 0, db_b = -99;        // while it is on: above the noise, on antenna 1 and 2
    float duty = 0;                  // share of the time it is on, 0..1
    std::string detail;              // "NTSC", "PAL", "wide", "narrow", "ofdm"
    int64_t seen_ms = 0;
    int visits = 0, misses = 0;
  };
  std::vector<Source> sources();

private:
  struct Grid {  // one band's picture, kCell MHz per cell; NaN: not looked at yet
    double lo = 0;
    std::vector<float> mean, peak, med, occ;
    void init(double lo_mhz, double hi_mhz);
  };
  static constexpr double kCell = 0.5;
  void plan_locked();
  void merge_locked(const std::vector<Source> &found, double lo, double hi);

  std::mutex _m;
  Band _band = Band::Check;
  std::vector<double> _plan;
  size_t _at = 0;
  int _pass = 0;  // odd sweeps sit half a step over, so nothing always falls on a step's edge or centre
  bool _checking = false, _checked = false;
  size_t _done = 0;  // steps taken in of the check's _total
  size_t _total = 0;
  Grid _g5, _g24;
  std::vector<Source> _src;
  float _hop[96] = {};       // 2.4 GHz: short narrow bursts per MHz (fading)
  float _hop_db = 0, _hop_duty = 0;
  uint64_t _seq = 0;
  double _last_centre = 0;
  int64_t _overload_ms = 0;
  double _overload_mhz = 0;
};

}  // namespace arx
