// kepyur: analog FPV video decoder (FM composite -> 8-bit grey frames). Shared by the app and the desktop
// tools. Grown from vtx-spike/viewer/vtxview.cpp.
//
//   FrontEnd fe(fs_in, shift_hz, on_frame);   // fs_in 40e6 (halfband to 20 MS/s) or 20e6
//   for (each IQ sample) fe.feed(x);
//
// Single-threaded: feed() and every callback run on the caller's thread (AnalogRX two-core decoding: the callbacks
// on the decoder's second thread; async frames: the FrameSink on the frame thread).
#pragma once
#include <atomic>
#include <complex>
#include <cstdint>
#include <functional>
#include <vector>

namespace kp {

using cf = std::complex<float>;

struct VideoStd {
  double T_us;   // line period
  double a0_us;  // active video start after the hsync leading edge
  double aw_us;  // active video width
  int active;    // active lines per field
  int skip;      // lines from the field's first broad pulse to the first active line
  const char *name;
};
extern const VideoStd kNtsc, kPal;

// A finished picture, 4 bytes per pixel (R, G, B, 0xff). Valid only during the callback.
struct Frame {
  const uint8_t *data;
  int width, height;  // 720 x 480 (NTSC) / 720 x 576 (PAL)
  const VideoStd *std;
};
using FrameSink = std::function<void(const Frame &)>;

// AnalogRX low latency: one picture line, handed out the moment the decoder has drawn it (about a line after it
// arrived) instead of at the end of its field. 4 bytes per pixel (R, G, B, 0xff); valid only during the callback.
// row: the line within its field (0 .. active-1); field 0 is the lower field (frame lines 2*row + 1), field 1 the
// upper (2*row). A line patched again later (sparkle repair) is handed out again.
struct Line {
  const uint8_t *data;
  int width, row, field, active;
  const VideoStd *std;
  double t_s = 0;  // when the newest samples of the line arrived (steady clock, s): set by the caller of decode(), 0 = unknown
};
using LineSink = std::function<void(const Line &)>;

struct DecoderStats {
  bool acquiring = true;
  float sign = 1, tip = 0, blank = 0;     // levels in MHz of discriminator output
  uint64_t lines = 0, lines_locked = 0;   // since the last acquisition
  uint64_t fields = 0, frames = 0;        // since construction
  // AnalogRX vertical flywheel: fields not of the standard's length or not after the other kind (bench), fields
  // begun where they were due with no vsync found (a fade), and begun on a vsync found right where it was due
  uint64_t field_bad = 0, vfree = 0, vconfirm = 0;
  uint64_t vgaps = 0, bridged = 0;  // AnalogRX FrontEnd::gap(): fields cut short by a gap, and gaps bridged
  uint64_t acquisitions = 0, losses = 0;  // successful acquisitions, lock losses
  uint64_t rephases = 0;                  // line grid moved onto a jumped signal without re-acquiring
  // AnalogRX sparkle repair (set_repair): FM clicks patched over, and badly hit lines kept from the last field
  uint64_t clicks_repaired = 0, lines_kept = 0;
  double line_us = 0;                     // tracked line period
  float lock_recent = 0;                  // locked fraction over the last ~2 fields
  bool colour = false;                    // colour is being decoded (burst present and steady)
  float burst_err = 0;                    // mean burst phase error (rad)
  float dn_noise = 0;                     // AnalogRX denoise: the picture's estimated noise (0..255 steps)
  float dn_still = 0;                     // ... and the fraction of the last field it blended (0..1)
  int wide = -1;                          // AnalogRX: the camera's widescreen signal (PAL WSS / NTSC ID-1): -1 none, 0 4:3, 1 16:9
  const char *std_name = "?";
};

struct DecoderOpts {
  int width = 720;
  bool fields = true;          // true: every field, line-doubled (60/50 Hz, no combing); false: woven frames
  int std_force = 0;           // 0 auto, 1 NTSC, 2 PAL
  bool force_invert = false;   // only try sync at the high-frequency end
  bool colour = true;          // decode colour (falls back to grey when there is no usable burst)
  // AnalogRX: how colour is kept out of the picture's brightness (NTSC; PAL always uses the notch).
  //  0 = classic: 3 MHz 4th-order low-pass + a notch at the subcarrier (rings ~4 px after every edge)
  //  1 = comb: a gentle 4.8 MHz low-pass, colour cancelled with the line before (no ringing, sharper)
  // -1 = from the environment, ARX_LUMA=classic|comb (default comb)
  int luma_filter = -1;
  LineSink lines;  // AnalogRX low latency: every line as it is drawn (on the decoding thread); empty = none
};

class Decoder;

// AnalogRX: sparkle repair, for every decoder in the process (takes effect at once). The white / black
// sparkles of a weak signal are FM "clicks": the carrier's envelope collapses and its phase slips a turn. The
// front end marks those instants; the decoder, which draws each line about a line after it arrives, patches the
// picture over each mark (a straight line between the good points either side; sync is left alone) and redraws
// a badly hit line from the lines above and below it. Nothing is held back: no delay is added.
void set_repair(bool on);
bool repair_on();

// AnalogRX: adaptive comb (NTSC comb mode), for every decoder in the process. The comb separates colour from
// brightness by comparing each line with the one before; where that line is clearly different (OSD text,
// horizons) it leaves a halo and false colour. There the brightness falls back to the notch filter and the
// colour is faded out. Uses only the line before: no delay is added.
void set_adaptive_comb(bool on);
bool adaptive_comb_on();

// AnalogRX: smooth lines (DecoderOpts::fields), for every decoder in the process. A field is every other line of
// the picture; it used to be shown with each line twice (stair-stepped edges, and the two fields half a line
// apart, so the picture shimmered up and down). On: each field's lines go in their own place and the lines
// between are interpolated along edges (edge-based line averaging). Done as each field ends: no delay.
void set_smooth_lines(bool on);
bool smooth_lines_on();

// AnalogRX two-core decoding, for every decoder in the process (takes effect at the next decode() call). One feed's
// decoding is the per-sample filters (sync, brightness, comb, adaptive comb) and then everything that follows them
// (colour, line sync, drawing the lines, building the pictures). On: the filters stay on the decode() caller's
// thread and the rest runs on a second thread of the decoder's own, a few hundred microseconds behind, so one feed
// uses two cores. The picture is the same; for slower PCs whose one core can't keep up with one feed.
void set_two_core_decode(bool on);
bool two_core_decode_on();
// Called at the start of each thread the decoder starts (the second decoding thread): e.g. to raise its priority
// like the caller's. what: "decode 2", or "pictures" (the async frames thread).
void set_thread_hook(void (*hook)(const char *what));
// A label for this thread (e.g. "slot 3"; the string must outlive the decoder). The threads a decoder starts from
// it get the same label, so the hook can tell whose they are (thread_tag(): this thread's, or null).
void set_thread_tag(const char *tag);
const char *thread_tag();
void run_thread_hook(const char *what);  // (the decoder's own threads, at their start)
// Treat floating point values too small to matter (denormals, below ~1e-38) as zero on this thread. Filters
// decaying towards silence produce them, and the CPU computes them many times slower. demod() and decode() do it
// for their threads themselves.
void flush_denormals();

// AnalogRX HD picture: three features switched per front end (one feed), any time, from any thread.
//  denoise         steady picture. Each pixel is compared with the same pixel of the previous field of the same
//                  kind (already shown); where it barely changed (OSD text, sky, a parked quad) the two are blended,
//                  so the noise averages out over several pictures; where it changed (motion) the new pixel is shown
//                  as it is. The threshold follows the picture's own noise. Only pictures already shown: no delay.
//  edge_colour     clean colour at sharp edges. Colour travels in a narrow band (about 1.2 MHz), so real colour can't
//                  change within a few pixels; the fringes either side of a sharp, strong brightness step (OSD text:
//                  white letters, black outline) are brightness detail mistaken for colour. Where the brightness
//                  spans most of black-to-white within +-4 pixels (or just above), the colour fades out. No delay.
//  channel_filter  before the FM discriminator, the signal is cut to about +-7 MHz around the carrier (an analog
//                  VTX's occupied width) instead of the whole captured band: less noise reaches the discriminator
//                  (fewer sparkles near the edge of range). ~0.75 us of filter delay.
//  still_weave     (smooth lines on) where nothing has moved, the line between a field's lines is the other
//                  field's real line (the field before: already shown) instead of an interpolation: full vertical
//                  detail on OSD text and anything else holding still. Moving parts are interpolated as before.
struct PictureOpts {
  bool denoise = false, edge_colour = false, channel_filter = false, still_weave = false;
};

// IQ (at fs_in) -> DC removal -> NCO -> [halfband /2 when fs_in >= 40e6] -> FM discriminator -> Decoder.
class FrontEnd {
public:
  FrontEnd(double fs_in, double shift_hz, FrameSink sink, const DecoderOpts &o = {});
  ~FrontEnd();
  void set_shift(double shift_hz);  // carrier offset from the stream centre (Hz) to bring to 0
  double shift() const { return _shift; }
  void feed(const cf *x, size_t n);  // demod + decode
  // The two halves, for running them on two threads: demod() -> discriminator output (MHz at fs_demod),
  // decode() -> frames. Each half is single-threaded.
  // bad (optional, sparkle repair): per output sample, 1 = the carrier's envelope collapsed there (a click)
  void demod(const cf *x, size_t n, std::vector<float> &out, std::vector<uint8_t> *bad = nullptr);
  void decode(const float *d, size_t n, const uint8_t *bad = nullptr);
  // AnalogRX: samples were lost before the next decode() (the PC fell behind). lost: how many, at fs_demod(), 0 when
  // not known. A short gap of a known length is bridged: the picture stays in place and the lines it took keep what
  // the last field had there. Otherwise the picture's vertical position is found again from the next vsync. Call on
  // the decode() thread.
  void gap(uint64_t lost = 0);
  DecoderStats stats() const;
  double fs_demod() const { return _fs_out; }
  // AnalogRX async frames: true = whole pictures are built and handed to the FrameSink on a thread of their own,
  // so the decoding thread goes straight on with the next lines (low latency). Call on the decoding thread.
  void set_async_frames(bool on);
  // AnalogRX HD picture (PictureOpts): takes effect from the next line / chunk
  void set_picture(const PictureOpts &p);
  PictureOpts picture() const;

private:
  double _fs_in, _fs_out, _shift = 0;
  bool _decimate;
  static constexpr int kHb = 23;   // halfband taps
  static constexpr int kTab = 4096;  // mixer table / chunk length
  float _h[kHb];
  std::vector<float> _tr, _ti;     // step^i, i < kTab
  cf _stepN{1, 0}, _rot{1, 0}, _dc{}, _prev{1, 0};
  std::vector<float> _wr, _wi;     // mixed samples with kHb-1 of history in front
  std::vector<float> _yr, _yi;     // decimated
  int _phase = 0;                  // start of the next halfband window in the next chunk (0 or 1)
  std::vector<float> _dbuf;
  Decoder *_dec;
  std::vector<float> _env;  // sparkle repair: each output sample's envelope (power)
  float _pref = 0;          // ... and its recent level
  // AnalogRX channel filter (PictureOpts::channel_filter): switch, taps and history at fs_demod
  std::atomic<bool> _chfilt{false};
  static constexpr int kCh = 31;
  float _ch[kCh];
  std::vector<float> _cr, _ci;  // kCh-1 of history, then this chunk
};

}  // namespace kp
