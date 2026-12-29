// fpvDROID's analog decoder and its combining of an adapter's two antennas (third_party/fpvdroid, by Auburn, GPL-2.0),
// for the radio's analog watch: what the "fpvDROID" choice of the Antennas drop-down uses in place of combine.h, fuse.h
// and kepyur's decoder. This header is all the app sees of it (theirs has kepyur's names).
//
// Against ours it holds a weak signal's lines by the fold of many of them, follows the carrier by the lines before (weak
// signal recovery), filters the picture's noise where it is level, and weighs the antennas by the noise they share.
#pragma once
#include <complex>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace arx {

// Called with each line of its log (level: kp::LogLevel's order: debug, info, warn, error).
void set_fpvd_log(void (*log)(int level, const char *line));

struct FpvdOpts {  // the picture switches (Settings -> Picture)
  bool comb = true, smooth = true;
  bool recover = true;  // weak signal recovery
  bool noise = true;    // noise filter (with comb)
  bool hold = true;     // rows destroyed by interference show the picture before
  bool levels = false;  // black and white at the camera's own range
};

struct FpvdPicture {
  const uint8_t *data;  // R, G, B, 0xff
  int width, height;    // 720 x 480 (NTSC) / 576 (PAL)
  bool pal;
};
struct FpvdLine {
  const uint8_t *data;
  int width, row, field, active;  // as kp::Line
  bool pal;
};

struct FpvdStats {
  bool acquiring = true, pal = false, colour = false;
  bool holding = false;   // a weak signal, held by the fold of its lines ...
  bool coasting = false;  // ... with nothing of it to be seen at the moment
  float tip = 0, blank = 0, sign = 1, lock_recent = 0, burst_err = 0;
  double line_us = 0;
  uint64_t lines = 0, lines_locked = 0, fields = 0, frames = 0, acquisitions = 0, losses = 0, rephases = 0;
  uint64_t fields_coasted = 0, lines_lost = 0, rows_held = 0;
  int wide = -1;
};

// One watch's decoder. demod() on one thread, decode() on another (or the same).
class FpvdEngine {
public:
  using cf = std::complex<float>;
  using PictureSink = std::function<void(const FpvdPicture &)>;
  using LineSink = std::function<void(const FpvdLine &)>;
  // A block on its way from demod() to decode()
  struct Block;
  struct Drop {
    void operator()(Block *b) const;
  };
  using BlockPtr = std::unique_ptr<Block, Drop>;

  // on_thread: called first on the thread async pictures come from (set_async)
  FpvdEngine(double fs, double shift_hz, PictureSink pictures, LineSink lines, std::function<void()> on_thread = {});
  ~FpvdEngine();
  void set(const FpvdOpts &o);  // any thread; from the next line on
  double fs_demod() const;
  // lost / gap: as FrontEnd::gap: samples (at fs_demod) lost before these; gap without lost: not known how many
  BlockPtr demod(const cf *x, size_t n, bool gap, uint64_t lost);
  void drop(BlockPtr dropped, Block &next);  // `dropped` is not decoded; `next` is the block after it
  void decode(BlockPtr b);
  static const std::vector<float> &samples(const Block &b);  // MHz, at fs_demod
  // Pictures handed out on a thread of their own, so that decode() goes straight on (low latency). decode() thread.
  void set_async(bool on);
  FpvdStats stats() const;  // decode() thread

private:
  struct Impl;
  std::unique_ptr<Impl> _i;
};

// The two antennas into one stream, and the chip's DC filter undone on each ahead of it (its "Blind spot repair"). One a
// radio: what it learns of the adapter is kept from watch to watch.
class FpvdAntennas {
public:
  using cf = std::complex<float>;
  FpvdAntennas();
  ~FpvdAntennas();
  void new_adapter();
  void reset(double fs, double shift_hz);  // a new stream
  void set_repair(bool on) { _want_repair = on; }  // the DC filter undone (from the next reset(); off: a simulated signal)
  void cut();                              // the next samples do not follow on from the last
  // Both paths as they came -> a: the stream to demodulate (b is changed too). gain_db < 0: not known.
  void process(cf *a, cf *b, size_t n, double gain_db);
  struct Stats {
    float snr_a_db = -99, snr_b_db = -99, snr_c_db = -99, b_share = 0, a_fade = 0, rescued = 0, coherence = 0;
    int lag = 0;
    bool lag_measured = false;
  };
  Stats take_stats();

private:
  struct Impl;
  std::unique_ptr<Impl> _i;
  bool _want_repair = true;
};

}  // namespace arx
