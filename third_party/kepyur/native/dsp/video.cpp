// kepyur video decoder. See video.h. The algorithm follows vtx-spike/viewer/vtxview.cpp (measured on a
// real R4 NTSC VTX: 93-96 % of lines locked); changes are marked "kepyur:".
#include "video.h"

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#if defined(__SSE__) || defined(_M_X64) || defined(__x86_64__)
#include <xmmintrin.h>  // AnalogRX: flush_denormals()
#endif

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "field_rhythm.h"
#include "log.h"

namespace kp {

const VideoStd kNtsc{63.5556, 9.4, 52.6, 240, 18, "NTSC"};
const VideoStd kPal{64.0, 10.5, 52.0, 288, 22, "PAL"};

namespace {

inline float fast_atan2(float y, float x) {
  const float ax = std::fabs(x), ay = std::fabs(y);
  const float mx = std::max(ax, ay), mn = std::min(ax, ay);
  const float a = mn / (mx + 1e-20f);
  const float s = a * a;
  float r = ((-0.0464964749f * s + 0.15931422f) * s - 0.327622764f) * s * a + a;
  if (ay > ax) r = 1.57079637f - r;
  if (x < 0) r = 3.14159274f - r;
  if (y < 0) r = -r;
  return r;
}

struct Biquad {  // RBJ low-pass
  float b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0, z1 = 0, z2 = 0;
  void design(double fc, double fs, double q = 0.7071) {
    const double w = 2 * M_PI * fc / fs, c = std::cos(w), s = std::sin(w), al = s / (2 * q);
    const double a0 = 1 + al;
    b0 = static_cast<float>((1 - c) / 2 / a0);
    b1 = static_cast<float>((1 - c) / a0);
    b2 = b0;
    a1 = static_cast<float>(-2 * c / a0);
    a2 = static_cast<float>((1 - al) / a0);
  }
  void bandpass(double fc, double fs, double q) {  // RBJ band-pass, 0 dB at fc
    const double w = 2 * M_PI * fc / fs, c = std::cos(w), al = std::sin(w) / (2 * q);
    const double a0 = 1 + al;
    b0 = static_cast<float>(al / a0);
    b1 = 0;
    b2 = static_cast<float>(-al / a0);
    a1 = static_cast<float>(-2 * c / a0);
    a2 = static_cast<float>((1 - al) / a0);
  }
  void notch(double fc, double fs, double q) {
    const double w = 2 * M_PI * fc / fs, c = std::cos(w), al = std::sin(w) / (2 * q);
    const double a0 = 1 + al;
    b0 = static_cast<float>(1 / a0);
    b1 = static_cast<float>(-2 * c / a0);
    b2 = b0;
    a1 = b1;
    a2 = static_cast<float>((1 - al) / a0);
  }
  inline float run(float x) {
    const float y = b0 * x + z1;
    z1 = b1 * x - a1 * y + z2;
    z2 = b2 * x - a2 * y;
    return y;
  }
};

}  // namespace

// ---- the decoder (streaming, one sample of discriminator output at a time, MHz) ----------------------
class Decoder {
  friend class FrontEnd;  // AnalogRX async frames
public:
  Decoder(double fs, FrameSink sink, const DecoderOpts &o) : fs(fs), sink(std::move(sink)), o(o) {
    // AnalogRX: 64 Ki samples (3.3 ms at 20 MS/s): room for two-core decoding's filter half to run ahead (kLead)
    // and for the track half to look back over the line before
    luma_ring.assign(kRing, 0);
    bad_ring.assign(kRing, 0);
    chroma_ring.assign(kRing, cf{});
    m_ring.assign(kRing, 0);
    cin_ring.assign(kRing, 0);
    ring_mask = kRing - 1;
    // chroma: mixed down by the subcarrier, 4th-order Butterworth low-pass at 1.2 MHz (U/V bandwidth)
    for (Biquad *b : {&cl_r1, &cl_i1}) b->design(1.2e6, fs, 0.54);
    for (Biquad *b : {&cl_r2, &cl_i2}) b->design(1.2e6, fs, 1.31);
    lp_luma.design(3.0e6, fs, 0.54);
    lp_luma2.design(3.0e6, fs, 1.31);
    lp_sync.design(1.0e6, fs);
    // AnalogRX comb luma: one gentle section (Q 0.6: no peaking, ~1 % overshoot), -3 dB near 4 MHz
    lp_wide.design(4.8e6, fs, 0.6);
    wide_ring.assign(kRing, 0);
    lp_vert.design(1.0e6, fs);  // adaptive comb: brightness below the colour band, line against line
    lf_ring.assign(kRing, 0);
    d_ring.assign(kRing, 0);
    comb_mode = o.luma_filter >= 0 ? o.luma_filter == 1 : [] {
      const char *e = std::getenv("ARX_LUMA");
      return !(e && std::string(e) == "classic");
    }();
    // colour/brightness registration: the classic chain was aligned by hand (0.21 us); the comb luma filter
    // is faster, so colour must come that much later relative to it
    {
      auto delay = [](Biquad a, Biquad *b, Biquad *c) {  // group delay at low frequency: impulse centroid
        double s = 0, sw = 0;
        for (int i = 0; i < 2048; i++) {
          float x = i == 0 ? 1.f : 0.f;
          x = a.run(x);
          if (b) x = b->run(x);
          if (c) x = c->run(x);
          s += x;
          sw += x * static_cast<double>(i);
        }
        return s != 0 ? sw / s : 0;
      };
      Biquad l1 = lp_luma, l2 = lp_luma2;
      const double classic = delay(l1, &l2, nullptr), comb = delay(lp_wide, nullptr, nullptr);
      cdel_comb = 0.21e-6 * fs + (classic - comb);
    }
    acq.resize(static_cast<size_t>(fs * 0.06));  // 60 ms
    hist.assign(800, 0);
    set_std(o.std_force == 2 ? kPal : kNtsc);
  }

  DecoderStats stats() const {
    DecoderStats s;
    s.dn_noise = dn_noise;
    s.dn_still = dn_still;
    s.acquiring = acquiring;
    s.sign = sign;
    s.tip = tip;
    s.blank = blank;
    s.lines = lines;
    s.lines_locked = lines_locked;
    s.fields = fields_seen;
    s.field_bad = field_bad;
    s.vfree = vfree;
    s.vconfirm = vconfirm;
    s.vgaps = vgaps;
    s.bridged = bridged.load(std::memory_order_relaxed);
    s.frames = frames_out;
    s.acquisitions = acquisitions;
    s.losses = losses;
    s.line_us = T / fs * 1e6;
    s.lock_recent = recent_n ? static_cast<float>(recent_locked) / recent_n : 0.f;
    s.std_name = std_->name;
    s.rephases = rephases;
    s.colour = colour_on;
    s.burst_err = c_err;
    s.clicks_repaired = clicks_repaired;
    s.lines_kept = lines_kept;
    s.wide = wide_state.load(std::memory_order_relaxed);
    return s;
  }

  // One sample: the filters (filter()), then everything after them (track()). AnalogRX two-core decoding runs the
  // two on different threads (decode_split()); here, one thread, they see each other's state exactly as it is.
  inline void push(float d, uint8_t bad = 0) {
    a_T = T;
    a_depth = blank - tip;
    a_comb = comb_on;
    a_std = std_;
    filter(d, bad);
    track();
  }

  // AnalogRX: the filter half. Everything it keeps is its own (the rings it writes, the filters' state); from the
  // track half it only reads a_T, a_depth, a_comb and a_std (copied in by push(), or published by the track thread).
  inline void filter(float d, uint8_t bad) {
    if (a_std != a_std_done) {  // a new video standard (acquisition): the filters at its subcarrier
      const double fsc = a_std == &kPal ? 4.43361875e6 : 315e6 / 88;
      luma_notch.notch(fsc, fs, 1.5);  // the subcarrier out of the picture (also the B/W herringbone)
      luma_notch_w.notch(fsc, fs, 1.5);  // AnalogRX adaptive comb: the same, on the comb's wide signal
      bp_chroma.bandpass(fsc, fs, 1.0);  // comb: the colour band of the line difference
      a_std_done = a_std;
    }
    const uint64_t n = nf++;  // (this half's own sample index)
    bad_ring[n & ring_mask] = bad;  // AnalogRX sparkle repair
    // sync path: 5 MHz LP + 3-point median; luma path: 3 MHz LP (two sections)
    const float s = lp_sync.run(d);
    m_ring[n & ring_mask] = std::max(std::min(med_a, med_b), std::min(std::max(med_a, med_b), s));
    med_b = med_a;
    med_a = s;
    if (a_comb) {
      // AnalogRX: NTSC colour flips phase from one line to the next. Half the difference with the same point
      // one line earlier (T samples, tracked) is colour plus vertical detail; band-passing it at the subcarrier
      // leaves the colour, and the brightness is the wide signal minus that. No notch, so no ringing.
      const float w = lp_wide.run(d);
      wide_ring[n & ring_mask] = w;
      float wp = w;
      const double qpos = static_cast<double>(n) - a_T;
      if (qpos > 1) {
        const int64_t q0 = static_cast<int64_t>(qpos);
        const float fr = static_cast<float>(qpos - q0);
        const float a = wide_ring[q0 & ring_mask], b = wide_ring[(q0 + 1) & ring_mask];
        wp = a + (b - a) * fr;
      }
      float luma = w - bp_chroma.run(0.5f * (w - wp));
      // AnalogRX adaptive comb: how different the line before is, below the colour band (so colour itself,
      // which flips from line to line, doesn't count), in sync depths; past ~0.25 fall back, fully by ~0.6
      const float lf = lp_vert.run(w);
      lf_ring[n & ring_mask] = lf;
      const float ln = luma_notch_w.run(w);
      cfade = 0;
      d_ring[n & ring_mask] = d;
      csrc = d;
      if (adaptive_comb_on() && qpos > 1) {
        const int64_t q0 = static_cast<int64_t>(qpos);
        const float fr = static_cast<float>(qpos - q0);
        const float pa = lf_ring[q0 & ring_mask], pb = lf_ring[(q0 + 1) & ring_mask];
        const float dv = std::fabs(lf - (pa + (pb - pa) * fr));
        vdiff += (dv - vdiff) * 0.35f;  // ~3 samples: a whole edge, not one noisy sample
        const float depth = std::max(a_depth, 0.2f);
        cfade = std::clamp((vdiff / depth - 0.25f) / 0.35f, 0.f, 1.f);
        luma += (ln - luma) * cfade;
        // and the colour combed too: half the difference with the line before keeps the colour (it flips from line
        // to line) and cancels brightness detail that continues down the picture (the strokes of OSD characters)
        const float da = d_ring[q0 & ring_mask], db = d_ring[(q0 + 1) & ring_mask];
        csrc = 0.5f * (d - (da + (db - da) * fr));
      }
      luma_ring[n & ring_mask] = luma;
    } else {
      luma_ring[n & ring_mask] = luma_notch.run(lp_luma2.run(lp_luma.run(d)));
    }
    cin_ring[n & ring_mask] = (a_comb ? csrc : d) * (1.f - cfade);  // AnalogRX adaptive comb: combed colour, faded at OSD edges
  }

  // AnalogRX: the track half: colour, the line grid, drawing the lines, the pictures. Sample n of the rings, which
  // filter() has written.
  inline void track() {
    const float m = m_ring[n & ring_mask];
    if (o.colour) {
      // the oscillator's phase belongs to the absolute sample index: burst and picture share it
      const cf c = cin_ring[n & ring_mask] * std::conj(lo);
      lo *= lo_step;
      if ((n & 4095) == 0) lo /= std::abs(lo);
      chroma_ring[n & ring_mask] = cf(cl_r2.run(cl_r1.run(c.real())), cl_i2.run(cl_i1.run(c.imag())));
    }
    const uint64_t now = n++;
    if (acquiring) {
      if (acq_n < acq.size())
        acq[acq_n++] = m;
      else
        acquire();
      return;
    }
    if (gated_lines < 64) track_levels(m);  // until the sync-gated measurement has settled
    const float w = sign * m;
    // pulse tracking
    if (!low && w < thr) {
      low = true;
      low_start = now;
      longrun = false;
    } else if (low) {
      if (!longrun && now - low_start > 0.3 * T) {
        longrun = true;
        if (!line_has_longrun) {
          line_has_longrun = true;
          line_longrun_start = low_start;
        }
      }
      if (w >= thr) {
        low = false;
        const double wid = (now - low_start) / fs * 1e6;
        if (wid > 3.0 && wid < 6.5) on_hsync(static_cast<double>(low_start));
      }
      line_low++;
    }
    // freewheel: line overdue by > 8 % with no edge
    if (line_start >= 0 && now > line_start + T * 1.08) {
      const double ls = line_start;
      miss_run++;
      count_line(false);
      render_line(ls, false);
      close_line(ls + T);
      check_lost();
    }
  }

private:
  double fs;
  FrameSink sink;
  DecoderOpts o;
  const VideoStd *std_ = &kNtsc;
  float sign = +1, tip = -1, blank = 0, thr = -0.5f;
  uint64_t n = 0;
  std::vector<float> luma_ring;
  std::vector<cf> chroma_ring;  // chroma at baseband (U/V before the burst rotation)
  size_t ring_mask;
  // kepyur: colour. A free-running oscillator at the nominal subcarrier mixes chroma to baseband; a
  // per-line PLL on the burst tracks the transmitter's subcarrier phase (and its small frequency error);
  // PAL: the burst's +-45 degree swing gives the V switch, and adjacent lines are averaged (PAL-D).
  Biquad cl_r1, cl_r2, cl_i1, cl_i2;
  cf lo{1, 0}, lo_step{1, 0};
  double c_phase = 0, c_dphi = 0;  // burst reference phase (rad) and its drift per line
  int64_t c_last_line = -1;
  float c_mag = 0, c_err = 1;      // burst amplitude (MHz), mean |phase error| (rad)
  bool colour_on = false;
  int c_good = 0;
  std::vector<cf> prev_uv;         // PAL-D: the previous line's U/V
  // AnalogRX comb luma (DecoderOpts::luma_filter)
  std::vector<float> wide_ring;
  // AnalogRX adaptive comb (set_adaptive_comb)
  std::vector<float> lf_ring;
  std::vector<float> d_ring;  // the discriminator output (colour comb)
  bool comb_mode = true, comb_on = false;
  // AnalogRX two-core decoding: what filter() hands to track() per sample (the sync path after its median; the
  // colour signal before mixing), filter()'s own sample index, and the track half's values it uses
  static constexpr size_t kRing = 65536;
  static constexpr uint64_t kLead = 32768;  // the filter half at most this far ahead (1.6 ms at 20 MS/s)
  std::vector<float> m_ring, cin_ring;
  // ... and the filter half: its filters, their state, its sample index and the values it uses from the track half,
  // together on cache lines of their own. (Interleaved with the track half's, which another core writes every
  // sample, the two cores would keep taking the shared lines from each other: the track half ran at half speed.)
  alignas(64) Biquad lp_sync;
  Biquad lp_luma, lp_luma2;  // classic luma (3 MHz, two sections) + luma_notch
  Biquad lp_wide, bp_chroma;  // AnalogRX comb luma (DecoderOpts::luma_filter)
  Biquad lp_vert, luma_notch, luma_notch_w;  // AnalogRX adaptive comb (set_adaptive_comb)
  float med_a = 0, med_b = 0;  // the sync path's median
  float vdiff = 0, cfade = 0, csrc = 0;
  uint64_t nf = 0;
  double a_T = 0;
  float a_depth = 0;
  bool a_comb = false;
  const VideoStd *a_std = nullptr, *a_std_done = nullptr;
  alignas(64) char filter_half_end = 0;  // (whatever follows starts on a new line)
  // ... published by the track thread for the filter half (two-core: read at each chunk)
  std::atomic<double> pub_T{0};
  std::atomic<float> pub_depth{0};
  std::atomic<bool> pub_comb{false};
  std::atomic<const VideoStd *> pub_std{nullptr};
  std::atomic<float> pub_blank{0};     // (bridge(): the blanking level as it comes in ...
  std::atomic<bool> pub_held{false};   // ... and whether a picture is held at all)
  // ... the track thread: samples filtered (t_avail) and tracked (t_done), under tm
  std::thread tw;
  std::mutex tm;
  std::condition_variable t_work, t_room;
  uint64_t t_avail = 0, t_done = 0;
  bool t_quit = false;
  double cdel_comb = 0;
  std::atomic<bool> dn_on{false}, ec_on{false};  // AnalogRX HD picture (FrontEnd::set_picture)
  // AnalogRX denoise: the row as it was last field, |difference| histogram for the noise estimate
  std::vector<uint32_t> dn_prev;
  std::vector<float> ec_y;  // AnalogRX edge colour: the row's brightness (0 black .. 1 white)
  std::vector<float> ec_up;  // ... and the row above it in this field
  int64_t ec_up_k = -2;
  uint64_t ec_up_f = ~0ull;
  uint32_t dn_hist[256] = {}, dn_chist[256] = {};
  uint64_t dn_px = 0, dn_blend = 0;
  float dn_noise = 3.f, dn_cnoise = 8.f, dn_still = 0;
  bool low = false, longrun = false;
  uint64_t low_start = 0;
  double T = 0, line_start = -1;
  uint64_t lines = 0, lines_locked = 0, line_idx = 0, acquisitions = 0, losses = 0;
  uint64_t field_bad = 0;
  // AnalogRX vertical flywheel (close_line, field_rhythm.h)
  FieldRhythm rhythm;
  uint64_t vfree = 0, vconfirm = 0, vgaps = 0;
  uint64_t line_low = 0;
  std::vector<uint8_t> bad_ring;         // AnalogRX sparkle repair: the front end's click marks, like luma_ring
  int64_t bad_from = -1;                 // first of the badly hit rows waiting for a good row below
  uint64_t mend_field = ~0ull;
  int mend_cur = -1;
  uint64_t clicks_repaired = 0, lines_kept = 0;  // lines_kept: rows mended from their neighbours
  bool line_has_longrun = false;
  uint64_t line_longrun_start = 0;
  bool prev_line_vsync = false;
  std::vector<float> acq;
  size_t acq_n = 0;
  bool acquiring = true;
  std::vector<uint8_t> fieldA, fieldB, frame;
  // AnalogRX async frames: the frame thread and the picture waiting for it (see deliver())
  bool async_frames = false;  // decoding thread
  std::thread fw;
  std::mutex fm;
  std::condition_variable fcv;
  std::vector<uint8_t> fp_a, fp_b, fp_mf, fp_mg;
  bool fp_weave = false;
  // AnalogRX still weave (PictureOpts::still_weave): each field's brightness a frame ago and its motion since
  std::atomic<bool> sw_on{false};
  std::vector<uint8_t> sw_prevA, sw_prevB, sw_motA, sw_motB, sw_y;
  uint64_t sw_seen[2] = {~0ull, ~0ull};  // fields_seen when each field (A, B) last ended: weave only with the field just before
  int fp_kind = 0, fp_w = 0, fp_h = 0;
  bool fp_upper = false, fp_have = false, f_quit = false;
  const VideoStd *fp_std = nullptr;
  bool haveA = false, haveB = false;
  int cur_field = -1;
  int64_t field_line0 = 0;
  uint64_t frames_out = 0, fields_seen = 0;
  // AnalogRX widescreen signal (vbi_line): the shape the camera says it sends
  std::atomic<int> wide_state{-1};  // -1 none heard, 0 4:3, 1 16:9 (squeezed into the 4:3 picture)
  int vbi_cand = -1, vbi_run = 0;
  uint64_t vbi_done = ~0ull, vbi_heard = 0;
  std::vector<uint32_t> hist;
  double hlo = -8, hhi = 8;
  int hdec = 0;
  uint64_t hist_count = 0;
  // kepyur: sync-gated levels: sync tip from the middle of each hsync pulse, blanking from the back porch,
  // measured on locked active lines and smoothed over ~64 lines. Picture content cannot move them (the
  // spike's histogram peaks could, and the threshold wandered with the scene).
  uint64_t gated_lines = 0;
  // kepyur: re-phase instead of re-acquire. After a jump in the signal (stream restart, a dropped bank)
  // the hsyncs keep coming, one line apart, but outside the PLL's window. A run of them on a steady grid
  // while the PLL freewheels moves the line grid onto them within a few lines.
  int miss_run = 0, stray_run = 0;
  double last_stray = -1;
  uint64_t rephases = 0;
  // kepyur: lock quality over a sliding window of lines (the spike counted since acquisition)
  static constexpr int kRecent = 1024;
  uint8_t recent[kRecent] = {};
  int recent_pos = 0, recent_n = 0, recent_locked = 0;

  void set_std(const VideoStd &s) {
    std_ = &s;
    T = s.T_us * 1e-6 * fs;
    fieldA.assign(static_cast<size_t>(o.width) * s.active * 4, 0);
    fieldB = fieldA;
    frame.assign(static_cast<size_t>(o.width) * s.active * 2 * 4, 0);
    const double fsc = &s == &kPal ? 4.43361875e6 : 315e6 / 88;
    const double a = 2 * M_PI * fsc / fs;
    lo_step = cf(static_cast<float>(std::cos(a)), static_cast<float>(std::sin(a)));
    // (the luma notch and comb band-pass at this subcarrier: filter() designs them when it sees the new std_)
    comb_on = comb_mode && &s == &kNtsc;  // PAL's colour needs a two-line comb: notch for now
    prev_uv.assign(o.width, cf{});
    colour_on = false;
    c_good = 0;
    c_last_line = -1;
  }

  void count_line(bool locked) {
    lines++;
    if (locked) lines_locked++;
    if (recent_n == kRecent) recent_locked -= recent[recent_pos];
    else recent_n++;
    recent[recent_pos] = locked;
    recent_locked += locked;
    recent_pos = (recent_pos + 1) % kRecent;
  }

  // kepyur: lost when fewer than 40 % of the last ~2 fields' lines found their hsync (a healthy picture
  // locks ~90 %: only the vertical interval freewheels). The spike used the ratio since acquisition.
  void check_lost() {
    const int window = std::min(kRecent, 2 * (std_ == &kPal ? 312 : 262));
    if (recent_n < window) return;
    if (recent_locked * 10 < recent_n * 4) {
      losses++;
      KP_LOGI("video: lost lock (%d/%d recent lines), re-acquiring", recent_locked, recent_n);
      restart_acquisition();
    }
  }

  void restart_acquisition() {
    acquiring = true;
    acq_n = 0;
    lines = lines_locked = 0;
    cur_field = -1;
    rhythm.reset();
    vhalf_n = 0;
    haveA = haveB = false;
    recent_n = recent_locked = recent_pos = 0;
    line_start = -1;
    gated_lines = 0;
    miss_run = stray_run = 0;
    last_stray = -1;
  }

  void track_levels(float m) {
    // level tracking histogram (every 8th sample), refreshed every ~40 ms
    if ((++hdec & 7) != 0) return;
    const float v = sign * m;
    const int nb = static_cast<int>(hist.size());
    const int b = static_cast<int>((v - hlo) / (hhi - hlo) * nb);
    if (b >= 0 && b < nb) {
      hist[b]++;
      hist_count++;
    }
    if (hist_count >= static_cast<uint64_t>(fs * 0.04 / 8)) {
      float t, bl;
      if (levels_from_hist(static_cast<uint32_t>(hist_count), t, bl)) {
        tip = 0.8f * tip + 0.2f * t;
        blank = 0.8f * blank + 0.2f * bl;
        thr = 0.5f * (tip + blank);
      }
      std::fill(hist.begin(), hist.end(), 0);
      hist_count = 0;
    }
  }

  bool levels_from(const std::vector<float> &buf, size_t cnt, float sgn, float &tip_o, float &blank_o) {
    std::fill(hist.begin(), hist.end(), 0);
    const int nb = static_cast<int>(hist.size());
    uint32_t total = 0;
    for (size_t i = 0; i < cnt; i += 4) {
      const float v = sgn * buf[i];
      const int b = static_cast<int>((v - hlo) / (hhi - hlo) * nb);
      if (b < 0 || b >= nb) continue;
      hist[b]++;
      total++;
    }
    const bool ok = levels_from_hist(total, tip_o, blank_o);
    std::fill(hist.begin(), hist.end(), 0);
    return ok;
  }

  bool levels_from_hist(uint32_t total, float &tip_o, float &blank_o) {
    const int nb = static_cast<int>(hist.size());
    if (total < 1000) return false;
    uint32_t c = 0;
    int p0 = 0, p1 = nb - 1;
    for (int i = 0; i < nb; i++) {
      c += hist[i];
      if (c >= total * 0.005) { p0 = i; break; }
    }
    c = 0;
    for (int i = nb - 1; i >= 0; i--) {
      c += hist[i];
      if (c >= total * 0.005) { p1 = i; break; }
    }
    if (p1 - p0 < 20) return false;
    std::vector<float> sm(nb, 0);
    for (int i = 0; i < nb; i++) {
      float s = 0;
      for (int k = -4; k <= 4; k++) {
        const int j = i + k;
        if (j >= 0 && j < nb) s += hist[j];
      }
      sm[i] = s / 9;
    }
    float mx = 0;
    for (int i = p0; i <= p1; i++) mx = std::max(mx, sm[i]);
    std::vector<int> peaks;
    const int dist = std::max(3, (p1 - p0) / 40);
    for (int i = p0; i <= p1; i++) {
      if (sm[i] < mx * 0.02) continue;
      bool ok = true;
      for (int k = -dist; k <= dist && ok; k++) {
        const int j = i + k;
        if (k != 0 && j >= 0 && j < nb && sm[j] > sm[i]) ok = false;
      }
      if (ok && (peaks.empty() || i - peaks.back() > dist)) peaks.push_back(i);
    }
    if (peaks.size() < 2) return false;
    const float bw = static_cast<float>((hhi - hlo) / nb);
    const float tipv = static_cast<float>(hlo) + (peaks[0] + 0.5f) * bw;
    const float span = (p1 - p0) * bw;
    for (size_t k = 1; k < peaks.size(); k++) {
      const float v = static_cast<float>(hlo) + (peaks[k] + 0.5f) * bw;
      if (v - tipv > 0.12f * span) {
        tip_o = tipv;
        blank_o = v;
        return true;
      }
    }
    return false;
  }

  // AnalogRX: the histogram takes the first bump above the sync tip for blanking. In a weak signal that can be noise on
  // the tip itself, or the picture's black: then the sync threshold is off and lines are missed. The pulses are known
  // now, so measure where each level is sent: the tip inside the pulse, blanking on the back porch after it.
  // From the last lines only: decoding goes on where they end, and the levels may sag within a field.
  bool porch_levels(const std::vector<double> &edges, float sgn, float &t, float &b) {
    const double us = 1e-6 * fs;
    std::vector<float> ts, bs;
    for (size_t k = edges.size() - 1; k > 0 && ts.size() < 24; k--) {
      const double iv = (edges[k] - edges[k - 1]) / us;
      if (iv < 62.5 || iv > 65.0) continue;  // a line apart: both real
      auto mean = [&](double from, double to) {
        const size_t i0 = static_cast<size_t>(edges[k - 1] + from * us), i1 = static_cast<size_t>(edges[k - 1] + to * us);
        float s = 0;
        for (size_t i = i0; i < i1; i++) s += acq[i];
        return sgn * s / static_cast<float>(i1 - i0);
      };
      ts.push_back(mean(1.2, 3.6));  // (as measure_levels)
      bs.push_back(mean(5.8, 8.8));
    }
    if (ts.size() < 10) return false;
    std::nth_element(ts.begin(), ts.begin() + ts.size() / 2, ts.end());
    std::nth_element(bs.begin(), bs.begin() + bs.size() / 2, bs.end());
    const float tm = ts[ts.size() / 2], bm = bs[bs.size() / 2];
    if (bm - tm < 0.05f) return false;
    t = tm;
    b = bm;
    return true;
  }

  // acquisition: pick polarity + levels + line period from a 60 ms buffer
  void acquire() {
    float best = 0, bt = 0, bb = 0, bs = 0;
    std::vector<double> best_edges;
    for (float sgn : {+1.f, -1.f}) {
      if (o.force_invert && sgn > 0) continue;
      float t, b;
      if (!levels_from(acq, acq_n, sgn, t, b)) continue;
      const float th = 0.5f * (t + b);
      std::vector<double> edges;
      bool lo = false;
      size_t ls = 0;
      for (size_t i = 0; i < acq_n; i++) {
        const float v = sgn * acq[i];
        if (!lo && v < th) {
          lo = true;
          ls = i;
        } else if (lo && v >= th) {
          lo = false;
          const double w = (i - ls) / fs * 1e6;
          if (w > 3.0 && w < 6.5) edges.push_back(static_cast<double>(ls));
        }
      }
      if (edges.size() < 30) continue;
      std::vector<double> good;
      for (size_t k = 1; k < edges.size(); k++) {
        const double iv = (edges[k] - edges[k - 1]) / fs * 1e6;
        if (iv > 62.5 && iv < 65.0) good.push_back(iv);
      }
      const float score = static_cast<float>(good.size()) / (edges.size() - 1);
      KP_LOGD("video acq: sign %+.0f tip %.2f blank %.2f, %zu pulses, score %.2f", sgn, t, b, edges.size(), score);
      if (score > best && !good.empty()) {
        best = score;
        bs = sgn;
        bt = t;
        bb = b;
        best_edges = edges;
        std::sort(good.begin(), good.end());
        const double Tus = good[good.size() / 2];
        if (!o.std_force) {
          const VideoStd &s = std::fabs(Tus - kNtsc.T_us) < std::fabs(Tus - kPal.T_us) ? kNtsc : kPal;
          if (&s != std_) set_std(s);
        }
        T = Tus * 1e-6 * fs;
      }
    }
    if (best > 0.3f) {
      gated_lines = porch_levels(best_edges, bs, bt, bb) ? 64 : 0;  // measured already: no histogram either
      sign = bs;
      tip = bt;
      blank = bb;
      thr = 0.5f * (tip + blank);
      acquiring = false;
      line_start = -1;
      acquisitions++;
      KP_LOGI("video: acquired, sync %s end, tip %.2f blank %.2f MHz, line %.3f us -> %s, score %.2f",
              sign > 0 ? "low" : "high", tip, blank, T / fs * 1e6, std_->name, best);
    }
    acq_n = 0;
  }

  // Burst: chroma over the burst window (NTSC 5.3-7.8 us, PAL 5.6-7.85 us after the hsync edge; the
  // chroma filter delays it ~0.35 us). Updates the reference phase; returns false when there is none.
  bool burst(double ls, bool &pal_v) {
    const double us = 1e-6 * fs;
    const int64_t i0 = static_cast<int64_t>(ls + 6.0 * us), i1 = static_cast<int64_t>(ls + 7.8 * us);
    if (i1 >= static_cast<int64_t>(n) || static_cast<int64_t>(n) - i0 > static_cast<int64_t>(ring_mask)) return false;
    cf b{};
    for (int64_t i = i0; i < i1; i++) b += chroma_ring[i & ring_mask];
    b /= static_cast<float>(i1 - i0);
    const float mag = std::abs(b);
    const int64_t li = static_cast<int64_t>(line_idx);
    const double pred = c_last_line < 0 ? std::arg(b) : c_phase + c_dphi * (li - c_last_line);
    double e = std::arg(b * std::polar(1.f, static_cast<float>(-pred)));
    pal_v = false;
    if (std_ == &kPal) {
      // The burst sits 45 degrees either side of the reference: at baseband a normal line's burst (135 deg
      // in U/V) lands at -45, a V-switched line's (225 deg) at +45.
      pal_v = e > 0;
      e += pal_v ? -M_PI / 4 : M_PI / 4;
    }
    if (c_last_line < 0) {
      c_phase = pred + e;
      c_dphi = 0;
    } else {
      c_phase = pred + 0.2 * e;
      c_dphi += 0.01 * e / std::max<int64_t>(1, li - c_last_line);
    }
    c_phase = std::remainder(c_phase, 2 * M_PI);
    c_last_line = li;
    c_mag += 0.05f * (mag - c_mag);
    c_err += 0.05f * (static_cast<float>(std::fabs(e)) - c_err);
    // colour killer, with hysteresis: a burst near the expected size (~1/4 of the sync depth) and steady
    const bool ok = c_mag > 0.08f * (blank - tip) && c_err < 0.5f;
    c_good = ok ? std::min(c_good + 1, 60) : std::max(c_good - 2, 0);
    if (!colour_on && c_good >= 40) colour_on = true;
    if (colour_on && c_good == 0) colour_on = false;
    return colour_on;
  }

  // AnalogRX widescreen signal. A camera sending a 16:9 picture squeezed into the 4:3 frame can say so on a line
  // above the picture: PAL WSS (EN 300 294, line 23: run-in + start code at 5 MHz elements from ~11 us, then
  // biphase bits; bits 0-3 = 1110 is "16:9 full format") or NTSC ID-1 (IEC 61880, line 20: reference bits 1 0 at
  // fsc/8 from ~11.2 us, then 20 bits; bit 1 = 16:9, bit 2 = letterbox, bits 15-20 a CRC-6). The few lines around
  // the first picture line are tried once per field (timing searched +-1.5 us); three alike in a row set
  // wide_state, ~3 s without one clears it.
  void vbi_line(double ls) {
    const double us = 1e-6 * fs;
    const float white = blank + 2.5f * (blank - tip), yscale = 1.f / (white - blank);
    const auto y_at = [&](double t_us, float &y) {
      const double p = ls + t_us * us;
      const int64_t i0 = static_cast<int64_t>(p);
      if (i0 < 0 || i0 + 8 >= static_cast<int64_t>(n) || static_cast<int64_t>(n) - i0 > static_cast<int64_t>(ring_mask) - 8) return false;
      const float f = static_cast<float>(p - i0), v0 = luma_ring[i0 & ring_mask], v1 = luma_ring[(i0 + 1) & ring_mask];
      y = sign * (v0 + (v1 - v0) * f - sign * blank) * yscale;
      return true;
    };
    int result = -1;
    if (std_ == &kPal) {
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
        if (clear && ones % 2 == 1) result = bits[0] && bits[1] && bits[2] && !bits[3] ? 1 : 0;  // odd parity
      }
    } else {
      const double Tb = 8.0 / (315.0 / 88.0);  // us per bit (fsc / 8)
      constexpr int kN = 22;
      float e[kN];
      for (double off = -1.5; off <= 1.5 && result < 0; off += 0.1) {
        float lo = 1e9f, hi = -1e9f;
        bool ok = true;
        for (int i = 0; i < kN && ok; i++) ok = y_at(11.2 + off + (i + 0.5) * Tb, e[i]), lo = std::min(lo, e[i]), hi = std::max(hi, e[i]);
        if (!ok || hi - lo < 0.3f) continue;
        const float th = 0.5f * (lo + hi);
        int bit[kN];
        for (int i = 0; i < kN; i++) bit[i] = e[i] > th;
        if (!bit[0] || bit[1]) continue;  // reference 1 0
        unsigned crc = 0x3f;              // CRC-6, x^6 + x + 1, preset to ones, over bits 1-14
        for (int i = 2; i < 16; i++) {
          const unsigned fb = ((crc >> 5) & 1u) ^ static_cast<unsigned>(bit[i]);
          crc = (crc << 1) & 0x3fu;
          if (fb) crc ^= 0x03u;
        }
        unsigned got = 0;
        for (int i = 16; i < 22; i++) got = got << 1 | static_cast<unsigned>(bit[i]);
        if (got == crc) result = bit[2] && !bit[3] ? 1 : 0;  // 16:9, not letterboxed
      }
    }
    if (result < 0) return;
    vbi_done = fields_seen;
    vbi_heard = fields_seen;
    if (result == vbi_cand) vbi_run++;
    else vbi_cand = result, vbi_run = 1;
    if (vbi_run >= 3) wide_state.store(result, std::memory_order_relaxed);
  }

  void render_line(double ls, bool locked_line) {
    if (cur_field < 0) return;
    const int64_t k = static_cast<int64_t>(line_idx) - field_line0 - std_->skip;
    if (locked_line && k >= -4 && k <= 1 && vbi_done != fields_seen) vbi_line(ls);  // AnalogRX widescreen signal
    if (k < 0 || k >= std_->active) return;
    if (line_lost(ls)) return;  // AnalogRX: inside a bridged gap (gap_fill): the row keeps what it had
    if (locked_line) measure_levels(ls);
    const bool rep = repair_on();
    const bool hit = rep && patch_line(ls);  // AnalogRX sparkle repair: clicks patched; true = still badly hit
    bool pal_v = false;
    const bool col = o.colour && locked_line && burst(ls, pal_v);
    uint32_t *row = reinterpret_cast<uint32_t *>((cur_field == 0 ? fieldA : fieldB).data()) + static_cast<size_t>(k) * o.width;
    const double a0 = std_->a0_us * 1e-6 * fs, aw = std_->aw_us * 1e-6 * fs;
    const float white = blank + 2.5f * (blank - tip);
    const float yscale = 1.f / (white - blank);
    // chroma -> U/V in luma units: the burst is 20/92.5 (NTSC) or 0.15/0.7 (PAL) of black-to-white, and
    // demodulated chroma comes out as -(U + jV)/2 against a burst of +1/2 (see fpv_sim.py's composite())
    const float k_uv = 0.215f / std::max(c_mag, 1e-6f);
    const cf rot = std::polar(1.f, static_cast<float>(-c_phase));
    const double cdel = comb_on ? cdel_comb : 0.21e-6 * fs;  // chroma filter delay minus luma filter delay
    const bool pal = std_ == &kPal;
    const bool dn = dn_on.load(std::memory_order_relaxed);
    if (dn) dn_prev.assign(row, row + o.width);  // this row as it was shown last field
    const bool ec = col && ec_on.load(std::memory_order_relaxed);
    if (ec) ec_y.assign(o.width, 0.f);
    for (int x = 0; x < o.width; x++) {
      const double p = ls + a0 + aw * x / o.width;
      const int64_t i0 = static_cast<int64_t>(p);
      if (i0 + 8 >= static_cast<int64_t>(n) || static_cast<int64_t>(n) - i0 > static_cast<int64_t>(ring_mask) - 8) {
        row[x] = 0xff000000u;
        continue;
      }
      const float f = static_cast<float>(p - i0);
      const float v0 = luma_ring[i0 & ring_mask], v1 = luma_ring[(i0 + 1) & ring_mask];
      const float y = sign * (v0 + (v1 - v0) * f - sign * blank) * yscale;
      if (ec) ec_y[x] = y;
      float r = y, g = y, bl = y;
      if (col) {
        const double pc = p + cdel;
        const int64_t j0 = static_cast<int64_t>(pc);
        const float fc = static_cast<float>(pc - j0);
        const cf c0 = chroma_ring[j0 & ring_mask], c1 = chroma_ring[(j0 + 1) & ring_mask];
        const cf c = (c0 + (c1 - c0) * fc) * rot * k_uv;
        float u = -c.real(), v = -c.imag();
        if (pal) {
          if (pal_v) v = -v;
          const cf cur(u, v);
          const cf avg = 0.5f * (cur + prev_uv[x]);  // PAL-D: hue errors cancel between lines
          prev_uv[x] = cur;
          u = avg.real();
          v = avg.imag();
        }
        r = y + 1.140f * v;
        g = y - 0.395f * u - 0.581f * v;
        bl = y + 2.032f * u;
      }
      const auto q = [](float z) { return static_cast<uint32_t>(std::clamp(z * 255.f, 0.f, 255.f)); };
      row[x] = 0xff000000u | q(bl) << 16 | q(g) << 8 | q(r);  // bytes R, G, B, X
    }
    if (ec) {
      edge_colour_row(row, ec_up_k == k - 1 && ec_up_f == fields_seen);
      ec_up.swap(ec_y);
      ec_up_k = k;
      ec_up_f = fields_seen;
    }
    if (dn) denoise_row(row);
    if (rep) mend_rows(k, hit);
    if (o.lines) o.lines(Line{reinterpret_cast<const uint8_t *>(row), o.width, static_cast<int>(k), cur_field, std_->active, std_});
  }

  // AnalogRX clean colour at sharp edges (PictureOpts::edge_colour): where the brightness within +-4 pixels (and just above)
  // spans more than
  // half of black-to-white, the colour fades out (fully past 0.8): those fringes are brightness mistaken for colour.
  void edge_colour_row(uint32_t *row, bool up) {
    constexpr int R = 4;
    const int W = o.width;
    for (int x = 0; x < W; x++) {
      float lo = 1e9f, hi = -1e9f;
      for (int j = std::max(0, x - R); j <= std::min(W - 1, x + R); j++) lo = std::min(lo, ec_y[j]), hi = std::max(hi, ec_y[j]);
      if (up)  // and the row above (this field): the steps at the tops and bottoms of letters
        for (int j = std::max(0, x - 1); j <= std::min(W - 1, x + 1); j++) lo = std::min(lo, ec_up[j]), hi = std::max(hi, ec_up[j]);
      const float fade = std::clamp((hi - lo - 0.5f) / 0.3f, 0.f, 1.f);
      if (fade <= 0) continue;
      const uint32_t c = row[x];
      const float y = std::clamp(ec_y[x], 0.f, 1.f) * 255.f, keep = 1.f - fade;
      const auto m = [&](uint32_t ch) { return static_cast<uint32_t>(std::clamp(y + (static_cast<float>(ch) - y) * keep + 0.5f, 0.f, 255.f)); };
      row[x] = 0xff000000u | m((c >> 16) & 0xff) << 16 | m((c >> 8) & 0xff) << 8 | m(c & 0xff);
    }
  }

  // AnalogRX denoise: blend the freshly drawn row with the same row last field (dn_prev, what was shown) where the
  // two barely differ, brightness and colour each on its own (colour is far noisier on a weak signal, and the eye
  // forgives it lagging a little). sigma = that part's noise, from the last field's differences: under 1.5 sigma
  // the new value counts 1/4 (noise averages over ~7 pictures), past 3.5 sigma it is shown as drawn (motion: no
  // trails). Where the brightness moved, the colour follows it at once.
  void denoise_row(uint32_t *row) {
    const float ty1 = 1.5f * dn_noise, ty2 = 3.5f * dn_noise, iy = 1.f / (ty2 - ty1);
    const float tc1 = 1.5f * dn_cnoise, tc2 = 3.5f * dn_cnoise, ic = 1.f / (tc2 - tc1);
    constexpr float kMin = 0.25f;
    uint64_t blended = 0;
    for (int x = 0; x < o.width; x++) {
      const uint32_t c = row[x], p = dn_prev[x];
      const float cr = static_cast<float>(c & 0xff), cg = static_cast<float>((c >> 8) & 0xff), cb = static_cast<float>((c >> 16) & 0xff);
      const float pr = static_cast<float>(p & 0xff), pg = static_cast<float>((p >> 8) & 0xff), pb = static_cast<float>((p >> 16) & 0xff);
      const float cy = 0.299f * cr + 0.587f * cg + 0.114f * cb, py = 0.299f * pr + 0.587f * pg + 0.114f * pb;
      const float cu = cb - cy, cv = cr - cy, pu = pb - py, pv = pr - py;
      const float dy = std::fabs(cy - py), dc = std::max(std::fabs(cu - pu), std::fabs(cv - pv));
      dn_hist[std::min(255, static_cast<int>(dy * 4.f))]++;
      dn_chist[std::min(255, static_cast<int>(dc * 2.f))]++;
      const float ay = dy <= ty1 ? kMin : dy >= ty2 ? 1.f : kMin + (1.f - kMin) * (dy - ty1) * iy;
      float ac = dc <= tc1 ? kMin : dc >= tc2 ? 1.f : kMin + (1.f - kMin) * (dc - tc1) * ic;
      ac = std::max(ac, ay);
      if (ay >= 1.f && ac >= 1.f) continue;
      const float y = py + ay * (cy - py), u = pu + ac * (cu - pu), v = pv + ac * (cv - pv);
      const float r = y + v, b = y + u, g = (y - 0.299f * r - 0.114f * b) * (1.f / 0.587f);
      const auto q = [](float z) { return static_cast<uint32_t>(std::clamp(z + 0.5f, 0.f, 255.f)); };
      row[x] = 0xff000000u | q(b) << 16 | q(g) << 8 | q(r);
      blended++;
    }
    dn_px += o.width;
    dn_blend += blended;
  }

  // AnalogRX denoise: at each field's end, the noise from the differences seen. A still part of the picture
  // differs by |noise|, whose 25th percentile is ~0.34 sigma; motion only pushes the percentile up, so this
  // errs high in a busy picture (capped: a little less denoise there, never long trails).
  static float hist_sigma(const uint32_t *h, float per_bin, float lo, float hi) {
    uint64_t tot = 0;
    for (int i = 0; i < 256; i++) tot += h[i];
    if (tot < 10000) return -1;
    uint64_t c = 0;
    int p = 0;
    for (; p < 255; p++) {
      c += h[p];
      if (c * 4 >= tot) break;
    }
    return std::clamp((p + 0.5f) * per_bin / 0.34f, lo, hi);
  }
  void denoise_field_end() {
    const float sy = hist_sigma(dn_hist, 0.25f, 1.f, 8.f), sc = hist_sigma(dn_chist, 0.5f, 2.f, 64.f);
    if (sy > 0) dn_noise += 0.25f * (sy - dn_noise);
    if (sc > 0) dn_cnoise += 0.25f * (sc - dn_cnoise);
    if (sy > 0) dn_still = dn_px ? static_cast<float>(dn_blend) / dn_px : 0.f;
    std::memset(dn_hist, 0, sizeof dn_hist);
    std::memset(dn_chist, 0, sizeof dn_chist);
    dn_px = dn_blend = 0;
  }

  // AnalogRX sparkle repair: up to 3 badly hit rows in a row are redrawn from the good rows above and below
  // them in the same field (blended by distance), once the row below has come in. Nothing older is used, so
  // there is no tearing in motion; a longer run is left as it is.
  void mend_rows(int64_t k, bool hit) {
    if (mend_field != fields_seen || mend_cur != cur_field) {
      mend_field = fields_seen;
      mend_cur = cur_field;
      bad_from = -1;
    }
    if (hit) {
      if (bad_from < 0) bad_from = k;
      return;
    }
    if (bad_from >= 1 && k - bad_from <= 3) {
      uint8_t *buf = (cur_field == 0 ? fieldA : fieldB).data();
      const size_t rowb = static_cast<size_t>(o.width) * 4;
      const uint8_t *top = buf + static_cast<size_t>(bad_from - 1) * rowb, *bot = buf + static_cast<size_t>(k) * rowb;
      const int span = static_cast<int>(k - (bad_from - 1));
      for (int64_t r = bad_from; r < k; r++) {
        const int wb = static_cast<int>(r - (bad_from - 1)), wt = span - wb;
        uint8_t *dst = buf + static_cast<size_t>(r) * rowb;
        for (size_t x = 0; x < rowb; x++) dst[x] = static_cast<uint8_t>((top[x] * wt + bot[x] * wb + span / 2) / span);
        lines_kept++;
        if (o.lines) o.lines(Line{dst, o.width, static_cast<int>(r), cur_field, std_->active, std_});  // AnalogRX low latency
      }
    }
    bad_from = -1;
  }

  // AnalogRX sparkle repair. Patches the picture of the line starting at ls: each run of marked samples
  // (widened by the luma / chroma filters' spread) becomes a straight line between the points either side, in
  // the filtered luma and chroma. Returns true when the line is still badly hit (over 8 % of it lost, or a run
  // too long to patch): mend_rows() then redraws it from its neighbours.
  bool patch_line(double ls) {
    const double a0 = std_->a0_us * 1e-6 * fs, aw = std_->aw_us * 1e-6 * fs;
    const int64_t s0 = static_cast<int64_t>(ls + a0) - 4, s1 = static_cast<int64_t>(ls + a0 + aw) + 4;
    if (s1 + 16 >= static_cast<int64_t>(n) || static_cast<int64_t>(n) - s0 > static_cast<int64_t>(ring_mask) - 32) return false;
    constexpr int kBack = 3, kFwd = 8, kMaxRun = 64;  // filter spread (samples) either side; longest patch
    int64_t lost = 0;
    bool too_long = false;
    for (int64_t i = s0; i < s1;) {
      if (!bad_ring[i & ring_mask]) {
        i++;
        continue;
      }
      int64_t j = i;
      while (j < s1 + kFwd && bad_ring[j & ring_mask]) j++;
      lost += j - i;
      const int64_t a = i - kBack, b = j + kFwd;  // patch [a, b): anchors a - 1 and b
      if (b - a <= kMaxRun) {
        const float la = luma_ring[(a - 1) & ring_mask], lb = luma_ring[b & ring_mask];
        const cf ca = chroma_ring[(a - 1) & ring_mask], cb = chroma_ring[b & ring_mask];
        const float inv = 1.f / static_cast<float>(b - a + 1);
        for (int64_t q = a; q < b; q++) {
          const float t = static_cast<float>(q - a + 1) * inv;
          luma_ring[q & ring_mask] = la + (lb - la) * t;
          chroma_ring[q & ring_mask] = ca + (cb - ca) * t;
        }
        clicks_repaired++;
      } else {
        too_long = true;
      }
      i = j;
    }
    return too_long || lost > 0.08 * aw;
  }

  float ring_mean(double from, double to) {
    const int64_t i0 = static_cast<int64_t>(from), i1 = static_cast<int64_t>(to);
    if (i1 >= static_cast<int64_t>(n) || static_cast<int64_t>(n) - i0 > static_cast<int64_t>(ring_mask)) return NAN;
    float s = 0;
    for (int64_t i = i0; i < i1; i++) s += luma_ring[i & ring_mask];
    return sign * s / static_cast<float>(i1 - i0);
  }

  static constexpr float kFollow = 1.f / 16;
  void measure_levels(double ls) {
    const double us = 1e-6 * fs;
    const float t = ring_mean(ls + 1.2 * us, ls + 3.6 * us);  // hsync is 4.7 us
    const float b = ring_mean(ls + 5.8 * us, ls + 8.8 * us);  // back porch (burst averages out)
    if (std::isnan(t) || std::isnan(b) || b - t < 0.05f) return;
    // AnalogRX: a camera's or transmitter's coupling can let the whole signal sag and rise within every field, by most
    // of a sync's depth. The two levels move together then: that part is followed within some 16 lines, and the distance
    // between them, which hardly ever changes, slowly as before.
    const float a = gated_lines < 64 ? 0.1f : 1.f / 64, both = 0.5f * ((t - tip) + (b - blank));
    tip += a * (t - tip - both) + kFollow * both;
    blank += a * (b - blank - both) + kFollow * both;
    thr = 0.5f * (tip + blank);
    gated_lines++;
  }
  // AnalogRX smooth lines: field f (the upper field when upper) into the frame at its own lines, the lines
  // between from the field lines above (p) and below (q), averaged along whichever of 5 directions matches best
  // (so a diagonal edge stays a clean diagonal instead of a staircase).
  // AnalogRX still weave (g, mf, mg given): where nothing has moved, the line between is the other field's real line
  // (g, the field before this one: already shown) instead of the interpolation: full vertical detail on OSD text and
  // anything else holding still. mf / mg: this field's and the other field's motion (|brightness change| against
  // the same field a frame earlier); past kStill the interpolation takes over, fully by kMoving (no combing).
  static constexpr int kStill = 10, kMoving = 26;
  static void build_field(uint8_t *out, const uint8_t *f, bool upper, int W, int A, const uint8_t *g = nullptr,
                          const uint8_t *mf = nullptr, const uint8_t *mg = nullptr) {
    const size_t rowb = static_cast<size_t>(W) * 4;
    for (int r = 0; r < A; r++) std::memcpy(out + (2 * r + (upper ? 0 : 1)) * rowb, f + r * rowb, rowb);
    auto lum = [](const uint8_t *px) { return px[0] + 2 * px[1] + px[2]; };
    for (int r = 0; r < A; r++) {
      const int line = upper ? 2 * r + 1 : 2 * r;
      const int rp = upper ? r : std::max(r - 1, 0), rq = upper ? std::min(r + 1, A - 1) : r;
      const uint8_t *p = f + rp * rowb, *q = f + rq * rowb;
      uint8_t *dst = out + line * rowb;
      // the other field's line here is its row r (lower field A: frame line 2r + 1; upper B: 2r)
      const uint8_t *gr = g ? g + r * rowb : nullptr;
      const uint8_t *m1 = mf ? mf + static_cast<size_t>(rp) * W : nullptr, *m2 = mf ? mf + static_cast<size_t>(rq) * W : nullptr;
      const uint8_t *m3 = mg ? mg + static_cast<size_t>(r) * W : nullptr;
      for (int x = 0; x < W; x++) {
        int best = 0, bc = 1 << 30;
        for (int d = -2; d <= 2; d++) {
          const int xp = x + d, xq = x - d;
          if (xp < 0 || xp >= W || xq < 0 || xq >= W) continue;
          const int c = std::abs(lum(p + xp * 4) - lum(q + xq * 4)) + (d ? 24 + 8 * std::abs(d) : 0);  // prefer straight down
          if (c < bc) bc = c, best = d;
        }
        const uint8_t *a = p + (x + best) * 4, *b = q + (x - best) * 4;
        if (!gr) {
          for (int k = 0; k < 4; k++) dst[x * 4 + k] = static_cast<uint8_t>((a[k] + b[k] + 1) >> 1);
          continue;
        }
        int m = 0;
        for (int j = std::max(0, x - 1); j <= std::min(W - 1, x + 1); j++) m = std::max({m, int(m1[j]), int(m2[j]), int(m3[j])});
        const int t = std::clamp((m - kStill) * 256 / (kMoving - kStill), 0, 256);  // 0 = still: weave, 256 = moving
        for (int k = 0; k < 4; k++) {
          const int e = (a[k] + b[k] + 1) >> 1, w = gr[x * 4 + k];
          dst[x * 4 + k] = static_cast<uint8_t>(w + (((e - w) * t) >> 8));
        }
      }
    }
  }

  // AnalogRX still weave: at a field's end, its motion against the same field a frame earlier, then this field
  // becomes the "frame earlier" for next time. Motion = how far the brightness is outside the range of the earlier
  // picture's pixel and its two neighbours: the line timing wobbles by a fraction of a pixel from frame to frame,
  // and a still sharp edge (OSD text) must not count as moving because of that.
  void field_motion(int which) {
    const std::vector<uint8_t> &f = which == 0 ? fieldA : fieldB;
    std::vector<uint8_t> &prev = which == 0 ? sw_prevA : sw_prevB, &mot = which == 0 ? sw_motA : sw_motB;
    const size_t n = f.size() / 4, W = static_cast<size_t>(o.width);
    if (prev.size() != n) prev.assign(n, 0), mot.assign(n, 255);
    sw_y.resize(n);
    for (size_t i = 0; i < n; i++) {
      const uint8_t *px = &f[i * 4];
      sw_y[i] = static_cast<uint8_t>((px[0] * 77 + px[1] * 150 + px[2] * 29) >> 8);
    }
    for (size_t i = 0; i < n; i++) {
      const size_t x = i % W;
      int lo = prev[i], hi = prev[i];
      if (x > 0) lo = std::min(lo, int(prev[i - 1])), hi = std::max(hi, int(prev[i - 1]));
      if (x + 1 < W) lo = std::min(lo, int(prev[i + 1])), hi = std::max(hi, int(prev[i + 1]));
      const int y = sw_y[i];
      mot[i] = static_cast<uint8_t>(std::min(255, std::max({0, y - hi, lo - y})));
    }
    prev.swap(sw_y);
    sw_seen[which] = fields_seen;
  }

  static void build_pair(uint8_t *out, const uint8_t *a, const uint8_t *b, int W, int A) {
    const size_t rowb = static_cast<size_t>(W) * 4;
    for (int r = 0; r < A; r++) {
      std::memcpy(out + (2 * r) * rowb, a + r * rowb, rowb);
      std::memcpy(out + (2 * r + 1) * rowb, b + r * rowb, rowb);
    }
  }

  // A finished picture to the sink: built here (the usual way), or (AnalogRX async frames, set_async_frames) the
  // field(s) copied and handed to the frame thread, which builds the picture and calls the sink there, so this
  // thread goes straight on drawing the next lines. kind: 0 = smooth field, 1 = field doubled, 2 = two fields woven.
  // kind 0 with still weave on: b is the other field, and the motion maps go along (see build_field)
  void deliver(int kind, const std::vector<uint8_t> &a, const std::vector<uint8_t> &b, bool upper) {
    frames_out++;
    if (!sink) return;
    const int W = o.width, A = std_->active;
    const std::vector<uint8_t> &mf = upper ? sw_motB : sw_motA, &mg = upper ? sw_motA : sw_motB;
    const size_t px = static_cast<size_t>(W) * A;
    const bool weave = kind == 0 && sw_on.load(std::memory_order_relaxed) && &a != &b && b.size() == px * 4 &&
                       mf.size() == px && mg.size() == px &&
                       sw_seen[upper ? 0 : 1] + 1 == sw_seen[upper ? 1 : 0];
    if (!async_frames) {
      if (kind == 0) build_field(frame.data(), a.data(), upper, W, A, weave ? b.data() : nullptr, weave ? mf.data() : nullptr, weave ? mg.data() : nullptr);
      else build_pair(frame.data(), a.data(), kind == 2 ? b.data() : a.data(), W, A);
      sink(Frame{frame.data(), W, 2 * A, std_});
      return;
    }
    if (!fw.joinable()) fw = std::thread([this, tag = thread_tag()] {
      set_thread_tag(tag);
      run_thread_hook("pictures");
      frame_thread();
    });
    {
      std::lock_guard<std::mutex> l(fm);
      fp_a.assign(a.begin(), a.end());  // a busy frame thread: the newer picture replaces the waiting one
      if (kind == 2 || weave) fp_b.assign(b.begin(), b.end());
      if (weave) fp_mf.assign(mf.begin(), mf.end()), fp_mg.assign(mg.begin(), mg.end());
      fp_weave = weave;
      fp_kind = kind;
      fp_upper = upper;
      fp_w = W;
      fp_h = A;
      fp_std = std_;
      fp_have = true;
    }
    fcv.notify_one();
  }

  void frame_thread() {
    std::vector<uint8_t> a, b, out, mf, mg;
    for (;;) {
      int kind, W, A;
      bool upper, weave;
      const VideoStd *st;
      {
        std::unique_lock<std::mutex> l(fm);
        fcv.wait(l, [&] { return fp_have || f_quit; });
        if (f_quit) return;
        fp_have = false;
        a.swap(fp_a);
        b.swap(fp_b);
        mf.swap(fp_mf);
        mg.swap(fp_mg);
        weave = fp_weave;
        kind = fp_kind, upper = fp_upper, W = fp_w, A = fp_h, st = fp_std;
      }
      out.resize(static_cast<size_t>(W) * 2 * A * 4);
      if (kind == 0) build_field(out.data(), a.data(), upper, W, A, weave ? b.data() : nullptr, weave ? mf.data() : nullptr, weave ? mg.data() : nullptr);
      else build_pair(out.data(), a.data(), kind == 2 ? b.data() : a.data(), W, A);
      sink(Frame{out.data(), W, 2 * A, st});
    }
  }

  void stop_frames() {
    if (!fw.joinable()) return;
    {
      std::lock_guard<std::mutex> l(fm);
      f_quit = true;
    }
    fcv.notify_one();
    fw.join();
  }

  // AnalogRX two-core decoding: filter() on the decode() caller's thread, track() on tw, which follows the filter
  // half through the rings. Each chunk the track thread publishes the values filter() uses (T, the levels, comb, the
  // standard): the filter half works with values a chunk or two old, which only drift slowly (a new standard after
  // an acquisition reaches it within ~0.2 ms).
  void publish() {
    pub_T.store(T, std::memory_order_relaxed);
    pub_depth.store(blank - tip, std::memory_order_relaxed);
    pub_comb.store(comb_on, std::memory_order_relaxed);
    pub_std.store(std_, std::memory_order_relaxed);
    pub_blank.store(sign * blank, std::memory_order_relaxed);
    pub_held.store(!acquiring && line_start >= 0 && blank - tip > 0.02f, std::memory_order_relaxed);
  }

  void track_thread();

  void decode_split(const float *d, size_t cnt, const uint8_t *bad) {
    if (!tw.joinable()) {  // (until now on one thread: n == nf)
      publish();
      t_avail = t_done = nf;
      t_quit = false;
      tw = std::thread([this, tag = thread_tag()] {
        set_thread_tag(tag);
        track_thread();
      });
    }
    size_t i = 0;
    while (i < cnt) {
      {
        std::unique_lock<std::mutex> l(tm);
        t_room.wait(l, [&] { return nf - t_done <= kLead; });
      }
      a_T = pub_T.load(std::memory_order_relaxed);
      a_depth = pub_depth.load(std::memory_order_relaxed);
      a_comb = pub_comb.load(std::memory_order_relaxed);
      a_std = pub_std.load(std::memory_order_relaxed);
      const size_t end = std::min(cnt, i + 4096);
      if (bad)
        for (; i < end; i++) filter(d[i], bad[i]);
      else
        for (; i < end; i++) filter(d[i], 0);
      {
        std::lock_guard<std::mutex> l(tm);  // (also makes the rings written above visible to the track thread)
        t_avail = nf;
      }
      t_work.notify_one();
    }
  }

  // back to one thread: the track thread finishes what is filtered, then ends
  void stop_track() {
    if (!tw.joinable()) return;
    {
      std::lock_guard<std::mutex> l(tm);
      t_quit = true;
    }
    t_work.notify_one();
    tw.join();
  }


  // AnalogRX vertical flywheel: fpvDROID's (github.com/Auburn/fpvDROID, GPL-2.0; field_rhythm.h, taken over
  // unchanged, and its half-line vertical sync, vsync_by_halves). The fields come at the standard's rhythm: an odd
  // field 262 lines (PAL 312) to the next one's start, an even one a line more, and the kind alternates. A field
  // whose vsync a fade hides is begun where it was due; a vsync found a line or two off, or as the wrong kind,
  // is put where the rhythm says; three in a row off the rhythm (early or far off), or three found by their half
  // lines that agree with each other and not with it, move the fields onto them. Which kind a start is, and so
  // which field goes on the even lines, is checked on every one.
  // AnalogRX: samples were lost upstream (the PC fell behind, a USB hiccup). A short gap of a known length is bridged
  // (the way Uncle-Wade's Play RX fork does it): that many samples at the blanking level go in where they were,
  // marked lost, so the line grid, the field and the flywheel go on across it as if the signal had dropped out for
  // that long, and the lines inside it keep what the field before had there. Otherwise the line count no longer
  // matches the picture: the half-drawn field is not shown and the next vsync places the field. gap() is called on
  // the decode() caller's thread; two-core decoding tracks behind it, so the cut is taken at its sample (gap_at).
  static constexpr uint8_t kLostMark = 3;  // bad_ring: a sample that never came
  static constexpr double kBridgeS = 0.005;
  std::atomic<uint64_t> gap_at{~0ull};
  std::atomic<uint64_t> bridged{0};
  std::vector<float> gap_fill;
  std::vector<uint8_t> gap_marks;

  // the samples to put in for a gap (gap_fill, gap_marks); false: not bridged
  bool bridge(uint64_t lost) {
    if (!tw.joinable()) publish();
    if (lost == 0 || static_cast<double>(lost) > kBridgeS * fs || !pub_held.load(std::memory_order_relaxed)) {
      gap_at.store(nf, std::memory_order_relaxed);
      return false;
    }
    gap_fill.assign(static_cast<size_t>(lost), pub_blank.load(std::memory_order_relaxed));
    gap_marks.assign(static_cast<size_t>(lost), kLostMark);
    bridged.fetch_add(1, std::memory_order_relaxed);
    return true;
  }

  // Was any of this line's picture lost? (a lost bank is longer than the third of a line between the points looked at)
  bool line_lost(double ls) const {
    const double a0 = ls + std_->a0_us * 1e-6 * fs, aw = std_->aw_us * 1e-6 * fs;
    for (int i = 0; i <= 3; i++) {
      const int64_t p = static_cast<int64_t>(a0 + aw * i / 3);
      if (p >= 0 && p < static_cast<int64_t>(n) && bad_ring[static_cast<size_t>(p) & ring_mask] == kLostMark) return true;
    }
    return false;
  }

  void take_gap() {
    if (n <= gap_at.load(std::memory_order_relaxed)) return;
    gap_at.store(~0ull, std::memory_order_relaxed);
    // the field being drawn has a hole in it: it is not finished or shown (the last whole picture stays up),
    // and nothing is drawn until the next vsync starts a field afresh
    vgaps++;
    rhythm.forget();
    vhalf_n = 0;
    cur_field = -1;
    haveA = haveB = false;
  }

  // fpvDROID's vertical sync of a weak signal (vert_sync.cpp), on this decoder's sync path (m_ring). In noise as
  // deep as the sync no run under the threshold lasts, but the mean over the middle of a half line still says
  // what it is: near the tip in a broad pulse, near blanking in an equalising one, at or above it in the picture.
  // Each line's two half lines are measured, and a vsync is the standard's six (PAL five) half lines nearer the
  // tip with one nearer blanking either side: known three lines after the line it began in.
  float vhalf[16] = {};
  uint64_t vhalf_n = 0;
  int vsync_by_halves(FieldStart &s) {
    const double us = 1e-6 * fs;
    const float depth = blank - tip;
    for (int half = 0; half < 2; half++) {
      const double h0 = line_start + half * 0.5 * T;
      const int64_t i0 = std::llround(h0 + 5.5 * us), i1 = std::llround(h0 + 26.0 * us);
      float q = 1;
      if (i0 >= 0 && i1 <= static_cast<int64_t>(n) && static_cast<int64_t>(n) - i0 < static_cast<int64_t>(kRing / 2) &&
          depth > 0.02f) {
        float sum = 0;
        int c = 0;
        for (int64_t i = i0; i < i1; i += 4, c++) sum += m_ring[static_cast<size_t>(i) & ring_mask];
        q = (sign * sum / static_cast<float>(c) - tip) / depth;
      }
      vhalf[vhalf_n++ & 15] = q;
    }
    if (vhalf_n < 12) return 0;
    const int nb = std_ == &kPal ? 5 : 6;
    const auto broad = [&](uint64_t back) { return vhalf[(vhalf_n - 1 - back) & 15] < 0.5f; };
    for (int even = 0; even < 2; even++) {
      const uint64_t first = static_cast<uint64_t>(7 - even);  // half lines back from the newest
      bool ok = !broad(first + 1) && !broad(first - static_cast<uint64_t>(nb));
      for (int k = 0; k < nb && ok; k++) ok = broad(first - static_cast<uint64_t>(k));
      if (ok) {
        s = FieldStart{even, static_cast<int64_t>(line_idx) - 3};
        return 1;
      }
    }
    return 0;
  }

  // A field start has been found, by the broad pulses' run (close_line) or by its half lines: the field begins
  // there, or where the rhythm says it is due, or the start is passed over
  int64_t vfield_lines() const { return std_ == &kPal ? 312 : 262; }  // in the standard's odd field
  void found_start(FieldStart s, bool by_run) {
    const FieldStart in_hand{cur_field, field_line0};
    // (the rest of a vsync whose start is in hand already: a run broken up by noise)
    if (by_run && cur_field >= 0 && s.line > field_line0 && s.line - field_line0 <= 3) return;
    const std::optional<FieldStart> at =
        by_run ? rhythm.found(in_hand, s, vfield_lines()) : rhythm.seen(in_hand, s, vfield_lines(), FieldRhythm::Signal::steady);
    if (!at) return;
    if (*at == s) vconfirm++;
    start_field(*at);
  }

  // A field begins at line s.line (the first of its vertical sync): the one before it is done
  void start_field(FieldStart s) {
    if (cur_field >= 0) denoise_field_end();  // AnalogRX denoise
    if (cur_field == 0) {
      haveA = true;
      if (sw_on.load(std::memory_order_relaxed)) field_motion(0);  // AnalogRX still weave
      if (o.fields) deliver(smooth_lines_on() ? 0 : 1, fieldA, fieldB, false);  // A is the lower field (measured)
    }
    if (cur_field == 1) {
      haveB = true;
      if (sw_on.load(std::memory_order_relaxed)) field_motion(1);
      if (o.fields) deliver(smooth_lines_on() ? 0 : 1, fieldB, fieldA, true);
    }
    if (!o.fields && haveA && haveB) {
      deliver(2, fieldB, fieldA, false);  // AnalogRX: B is the upper field (measured): it goes on the even lines
      haveA = haveB = false;
    }
    {  // bench: a field is 262/263 (NTSC) or 312/313 (PAL) lines, and the kinds alternate
      const int64_t len = s.line - field_line0;
      if (cur_field >= 0 && (len != vfield_lines() + cur_field || s.kind == cur_field)) field_bad++;
    }
    cur_field = s.kind;
    field_line0 = s.line;
    fields_seen++;
    if (fields_seen - vbi_heard > 150) wide_state.store(-1, std::memory_order_relaxed), vbi_run = 0;  // ~3 s unheard
    if (s.kind == 0) haveB = false;  // a frame is A then B
  }

  void close_line(double next_start) {
    take_gap();
    const bool vs = line_low > 0.5 * T;
    bool started = false;
    if (vs && !prev_line_vsync && line_has_longrun) {
      // field start: where the broad pulse began, in this line (odd field: at its start; even field: half way), or
      // half way through the last one when it only counted as a vsync line here (it was too little of that line)
      double vph = (static_cast<double>(line_longrun_start) - line_start) / T;
      const int64_t voff = static_cast<int64_t>(std::floor(vph + 0.25));
      vph -= static_cast<double>(voff);  // -> [-0.25, 0.75)
      const int64_t f0 = field_line0;
      found_start(FieldStart{std::fabs(vph) < 0.25 ? 0 : 1, static_cast<int64_t>(line_idx) + voff}, true);
      started = field_line0 != f0;
    }
    FieldStart hs{-1, 0};
    if (vsync_by_halves(hs)) found_start(hs, false);
    // the flywheel: no vsync where the field in hand should end
    if (!started)
      if (const std::optional<FieldStart> due = rhythm.overdue({cur_field, field_line0}, static_cast<int64_t>(line_idx))) {
        vfree++;
        start_field(*due);
      }
    prev_line_vsync = vs;
    line_idx++;
    line_low = 0;
    line_has_longrun = false;
    line_start = next_start;
  }

  void on_hsync(double edge) {
    if (line_start < 0) {
      line_start = edge;
      return;
    }
    const double pred = line_start + T;
    if (std::fabs(edge - pred) <= 0.08 * T) {
      const double ns = 0.6 * edge + 0.4 * pred;
      T = 0.995 * T + 0.005 * (ns - line_start);
      miss_run = 0;
      stray_run = 0;
      count_line(true);
      render_line(line_start, true);
      close_line(ns);
      check_lost();
      return;
    }
    // an hsync-width pulse off the grid: noise, an equalising pulse, or the picture has jumped
    if (last_stray >= 0 && std::fabs(edge - last_stray - T) < 0.03 * T) stray_run++;
    else stray_run = 1;
    last_stray = edge;
    if (stray_run >= 6 && miss_run >= 4) {
      rephases++;
      KP_LOGD("video: re-phased the line grid by %.1f us", (edge - line_start) / fs * 1e6);
      rhythm.forget();  // AnalogRX: the line count is off by a part of a line: the next vsync places the field
      line_start = edge;
      line_low = 0;
      line_has_longrun = false;
      stray_run = 0;
      miss_run = 0;
    }
  }
};

// ---- front end ----------------------------------------------------------------------------------------
// kepyur: block-wise and branch-free so the compiler vectorises it (the spike's per-sample loop used a whole
// phone core at 40 MS/s). Per chunk of <= kTab samples: DC removal (block mean, smoothed), mix by a
// precomputed rotation table, halfband /2 over a work array with 22 samples of history, discriminator.
FrontEnd::FrontEnd(double fs_in, double shift_hz, FrameSink sink, const DecoderOpts &o)
    : _fs_in(fs_in), _fs_out(fs_in >= 40e6 ? fs_in / 2 : fs_in), _decimate(fs_in >= 40e6) {
  for (int i = 0; i < kHb; i++) {
    const int k = i - kHb / 2;
    const double w = 0.5 - 0.5 * std::cos(2 * M_PI * (i + 0.5) / kHb);
    _h[i] = k == 0 ? 0.5f : static_cast<float>(std::sin(M_PI * k / 2) / (M_PI * k) * w);
  }
  _wr.assign(kHb - 1 + kTab, 0.f);
  _wi.assign(kHb - 1 + kTab, 0.f);
  {  // AnalogRX channel filter: windowed sinc (Hamming), -6 dB at 7.2 MHz, flat to ~6 MHz, stop past ~8.5 MHz
    const double fc = std::min(7.2e6, 0.45 * _fs_out) / _fs_out;
    double sum = 0;
    for (int i = 0; i < kCh; i++) {
      const int k = i - kCh / 2;
      const double w = 0.54 - 0.46 * std::cos(2 * M_PI * i / (kCh - 1));
      const double h = k == 0 ? 2 * fc : std::sin(2 * M_PI * fc * k) / (M_PI * k);
      _ch[i] = static_cast<float>(h * w);
      sum += h * w;
    }
    for (float &h : _ch) h = static_cast<float>(h / sum);
    _cr.assign(kCh - 1, 0.f);
    _ci.assign(kCh - 1, 0.f);
  }
  _dec = new Decoder(_fs_out, std::move(sink), o);
  set_shift(shift_hz);
}

FrontEnd::~FrontEnd() {
  _dec->stop_track();   // AnalogRX two-core decoding
  _dec->stop_frames();  // AnalogRX async frames
  delete _dec;
}

void FrontEnd::set_async_frames(bool on) { _dec->async_frames = on; }

void FrontEnd::gap(uint64_t lost) {
  if (_dec->bridge(lost)) decode(_dec->gap_fill.data(), _dec->gap_fill.size(), _dec->gap_marks.data());
}

void FrontEnd::set_picture(const PictureOpts &p) {
  _dec->dn_on = p.denoise;
  _dec->ec_on = p.edge_colour;
  _dec->sw_on = p.still_weave;
  _chfilt = p.channel_filter;
}

PictureOpts FrontEnd::picture() const {
  PictureOpts p;
  p.denoise = _dec->dn_on;
  p.edge_colour = _dec->ec_on;
  p.still_weave = _dec->sw_on;
  p.channel_filter = _chfilt;
  return p;
}

void FrontEnd::set_shift(double s) {
  _shift = s;
  _tr.resize(kTab);
  _ti.resize(kTab);
  for (int i = 0; i < kTab; i++) {
    const double a = -2 * M_PI * s / _fs_in * i;
    _tr[i] = static_cast<float>(std::cos(a));
    _ti[i] = static_cast<float>(std::sin(a));
  }
  const double a = -2 * M_PI * s / _fs_in * kTab;
  _stepN = cf(static_cast<float>(std::cos(a)), static_cast<float>(std::sin(a)));
  _rot = cf(1, 0);
}

DecoderStats FrontEnd::stats() const { return _dec->stats(); }

namespace {
// branch-free atan2 (same polynomial as fast_atan2) so the discriminator loop vectorises
inline float atan2_bf(float y, float x) {
  const float ax = std::fabs(x), ay = std::fabs(y);
  const float mx = ax > ay ? ax : ay, mn = ax > ay ? ay : ax;
  const float a = mn / (mx + 1e-20f);
  const float s = a * a;
  float r = ((-0.0464964749f * s + 0.15931422f) * s - 0.327622764f) * s * a + a;
  r = ay > ax ? 1.57079637f - r : r;
  r = x < 0 ? 3.14159274f - r : r;
  return y < 0 ? -r : r;
}
}  // namespace

void FrontEnd::demod(const cf *xs, size_t n, std::vector<float> &out, std::vector<uint8_t> *bad) {
  static thread_local const bool ftz = (flush_denormals(), true);
  (void)ftz;
  out.clear();
  const bool rep = repair_on() && bad;
  _env.clear();
  if (bad) bad->clear();
  const float k = static_cast<float>(_fs_out / (2 * M_PI) / 1e6);  // rad/sample -> MHz
  constexpr int H = kHb - 1;
  while (n > 0) {
    const int m = static_cast<int>(std::min<size_t>(n, kTab));
    // DC: block mean, smoothed across blocks (the adapter's DC line)
    float sr = 0, si = 0;
    for (int i = 0; i < m; i++) {
      sr += xs[i].real();
      si += xs[i].imag();
    }
    _dc += (cf(sr / m, si / m) - _dc) * 0.3f;
    const float dr = _dc.real(), di = _dc.imag();
    const float pr = _rot.real(), pi = _rot.imag();
    float *wr = _wr.data() + H, *wi = _wi.data() + H;
    const float *tr = _tr.data(), *ti = _ti.data();
    for (int i = 0; i < m; i++) {
      const float xr = xs[i].real() - dr, xi = xs[i].imag() - di;
      const float cr = pr * tr[i] - pi * ti[i], ci = pr * ti[i] + pi * tr[i];  // rot * step^i
      wr[i] = xr * cr - xi * ci;
      wi[i] = xr * ci + xi * cr;
    }
    _rot *= _stepN;
    if (m < kTab) {  // a short chunk: the next one starts at step^m, not step^kTab
      _rot = cf(pr, pi) * cf(tr[m], ti[m]);
    }
    _rot /= std::abs(_rot);
    // halfband /2 (or pass through), then the discriminator
    const size_t o0 = out.size();
    if (_decimate) {
      const float *r = _wr.data(), *q = _wi.data();
      int j0 = _phase;
      const int nout = m - 1 - j0 >= 0 ? (m - 1 - j0) / 2 + 1 : 0;  // windows that end inside this chunk
      _yr.resize(nout);
      _yi.resize(nout);
      for (int j = 0; j < nout; j++) {
        const int s0 = j0 + 2 * j;
        float a = 0.5f * r[s0 + kHb / 2], b = 0.5f * q[s0 + kHb / 2];
        for (int t = 0; t < kHb; t += 2) {
          a += _h[t] * r[s0 + t];
          b += _h[t] * q[s0 + t];
        }
        _yr[j] = a;
        _yi[j] = b;
      }
      _phase = j0 + 2 * nout - m;  // where the next window starts, relative to the next chunk
      std::memmove(_wr.data(), _wr.data() + m, H * sizeof(float));
      std::memmove(_wi.data(), _wi.data() + m, H * sizeof(float));
    } else {
      _yr.assign(wr, wr + m);
      _yi.assign(wi, wi + m);
    }
    const int ny = static_cast<int>(_yr.size());
    {  // AnalogRX channel filter: history always kept, so switching it on mid-stream is clean
      constexpr int C = kCh - 1;
      _cr.resize(C + ny);
      _ci.resize(C + ny);
      std::memcpy(_cr.data() + C, _yr.data(), ny * sizeof(float));
      std::memcpy(_ci.data() + C, _yi.data(), ny * sizeof(float));
      if (_chfilt.load(std::memory_order_relaxed)) {
        const float *r = _cr.data(), *q = _ci.data();
        for (int j = 0; j < ny; j++) {  // symmetric taps: half the multiplies
          float a = _ch[kCh / 2] * r[j + kCh / 2], b = _ch[kCh / 2] * q[j + kCh / 2];
          for (int t = 0; t < kCh / 2; t++) {
            a += _ch[t] * (r[j + t] + r[j + kCh - 1 - t]);
            b += _ch[t] * (q[j + t] + q[j + kCh - 1 - t]);
          }
          _yr[j] = a;
          _yi[j] = b;
        }
      }
      if (ny > 0) {
        std::memmove(_cr.data(), _cr.data() + ny, C * sizeof(float));
        std::memmove(_ci.data(), _ci.data() + ny, C * sizeof(float));
      }
    }
    out.resize(o0 + ny);
    float *d = out.data() + o0;
    float lr = _prev.real(), li = _prev.imag();
    if (ny > 0) {
      d[0] = atan2_bf(_yi[0] * lr - _yr[0] * li, _yr[0] * lr + _yi[0] * li) * k;
      for (int j = 1; j < ny; j++) {
        const float re = _yr[j] * _yr[j - 1] + _yi[j] * _yi[j - 1];
        const float im = _yi[j] * _yr[j - 1] - _yr[j] * _yi[j - 1];
        d[j] = atan2_bf(im, re) * k;
      }
      _prev = cf(_yr[ny - 1], _yi[ny - 1]);
    }
    if (rep)
      for (int j = 0; j < ny; j++) _env.push_back(_yr[j] * _yr[j] + _yi[j] * _yi[j]);
    xs += m;
    n -= m;
  }
  // AnalogRX sparkle repair: a click is where the envelope drops under kDip of its recent level (~2 ms) AND
  // the phase slips about a whole turn across that dip (the discriminator's area over it, against the level
  // either side). Indoors, wall echoes put dips in the envelope at certain brightness levels with no slip: those
  // are picture, not clicks, and are left alone.
  if (rep && !_env.empty()) {
    constexpr float kDip = 0.12f;  // -9 dB
    constexpr int kWiden = 2;
    constexpr double kSlip = 0.7;  // turns
    double m = 0;
    for (float e : _env) m += e;
    m /= _env.size();
    _pref = _pref <= 0 ? static_cast<float>(m) : _pref + 0.1f * (static_cast<float>(m) - _pref);
    const float thr = kDip * _pref;
    const size_t N = std::min(_env.size(), out.size());
    const double turns = 1e6 / _fs_out;  // MHz x one sample -> turns
    bad->assign(out.size(), 0);
    for (size_t i = 0; i < N;) {
      if (_env[i] >= thr) {
        i++;
        continue;
      }
      size_t j = i;
      while (j < N && _env[j] < thr) j++;
      const size_t a = i >= kWiden ? i - kWiden : 0, b = std::min(N, j + kWiden);
      bool click = true;  // at the very edge of this call it can't be told: treat it as one
      if (a >= 3 && b + 3 <= N) {
        const float base = (out[a - 1] + out[a - 2] + out[a - 3] + out[b] + out[b + 1] + out[b + 2]) / 6.f;
        double area = 0;
        for (size_t q = a; q < b; q++) area += out[q] - base;
        click = std::fabs(area * turns) > kSlip;
      }
      if (click)
        for (size_t q = a; q < b; q++) (*bad)[q] = 1;
      i = j;
    }
  }
}

void FrontEnd::decode(const float *d, size_t n, const uint8_t *bad) {
  static thread_local const bool ftz = (flush_denormals(), true);
  (void)ftz;
  if (two_core_decode_on()) {  // AnalogRX two-core decoding
    _dec->decode_split(d, n, bad);
    return;
  }
  _dec->stop_track();  // (switched off: back to one thread)
  if (bad)
    for (size_t i = 0; i < n; i++) _dec->push(d[i], bad[i]);
  else
    for (size_t i = 0; i < n; i++) _dec->push(d[i]);
}

void FrontEnd::feed(const cf *xs, size_t n) {
  std::vector<uint8_t> bad;
  demod(xs, n, _dbuf, &bad);
  decode(_dbuf.data(), _dbuf.size(), bad.empty() ? nullptr : bad.data());
}

// ---- AnalogRX: sparkle repair switch (every decoder in the process)
namespace {
std::atomic<bool> g_repair{false};
}
void set_repair(bool on) { g_repair = on; }
bool repair_on() { return g_repair.load(std::memory_order_relaxed); }

// ---- AnalogRX: adaptive comb switch (every decoder in the process)
namespace {
std::atomic<bool> g_acomb{false};
}
void set_adaptive_comb(bool on) { g_acomb = on; }
bool adaptive_comb_on() { return g_acomb.load(std::memory_order_relaxed); }

// ---- AnalogRX: smooth lines switch (every decoder in the process)
namespace {
std::atomic<bool> g_smooth{false};
}
void set_smooth_lines(bool on) { g_smooth = on; }
bool smooth_lines_on() { return g_smooth.load(std::memory_order_relaxed); }

// ---- AnalogRX: two-core decoding switch (every decoder in the process), thread hook, denormals
namespace {
std::atomic<bool> g_two_core{false};
std::atomic<void (*)(const char *)> g_thread_hook{nullptr};
}
void set_two_core_decode(bool on) { g_two_core = on; }
bool two_core_decode_on() { return g_two_core.load(std::memory_order_relaxed); }
void set_thread_hook(void (*hook)(const char *what)) { g_thread_hook = hook; }
namespace {
thread_local const char *t_tag = nullptr;
}
void set_thread_tag(const char *tag) { t_tag = tag; }
const char *thread_tag() { return t_tag; }
void run_thread_hook(const char *what) {
  if (auto h = g_thread_hook.load()) h(what);
}

void flush_denormals() {
#if defined(__SSE__) || defined(_M_X64) || defined(__x86_64__)
  _mm_setcsr(_mm_getcsr() | 0x8040);  // FTZ (results) + DAZ (inputs)
#elif defined(__aarch64__)
  uint64_t fpcr;
  __asm__ __volatile__("mrs %0, fpcr" : "=r"(fpcr));
  __asm__ __volatile__("msr fpcr, %0" : : "r"(fpcr | (uint64_t{1} << 24)));  // FZ
#endif
}

void Decoder::track_thread() {
  if (auto h = g_thread_hook.load()) h("decode 2");
  flush_denormals();
  for (;;) {
    uint64_t upto;
    {
      std::unique_lock<std::mutex> l(tm);
      t_work.wait(l, [&] { return t_avail > n || t_quit; });
      if (t_avail == n) return;  // (stopping, and everything filtered is tracked)
      upto = t_avail;
    }
    while (n < upto) {
      const uint64_t end = std::min<uint64_t>(upto, n + 2048);
      while (n < end) track();
      publish();
      {
        std::lock_guard<std::mutex> l(tm);
        t_done = n;
      }
      t_room.notify_one();
    }
  }
}

}  // namespace kp
