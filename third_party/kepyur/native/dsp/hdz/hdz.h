// kepyur-hd native decoder: 40 MS/s IQ of an HDZero VTX -> 960 x 720 frames (60 fps), or 720 x 536 (90 fps).
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace hdz {

// The 60 fps format (960 x 720): the largest; buffers are sized by it.
constexpr int W = 960, H = 720;
constexpr int ROWS = 90, UNITS = 60, UNIT = 62;              // picture rows of 8 lines, units per row, cells per unit
constexpr size_t STREAM = size_t(89 * UNITS + 50) * UNIT;    // cells of picture in a 426-symbol frame

// A picture format: the frame's shape on air and the picture's. A unit is 16 x 8 pixels: two luma blocks side by
// side, then its Cb and Cr halves, each block a run of cells. The same OFDM, header, XOR pattern and block coding
// in both; the 90 fps one (an HDZero Nano 90 at 90 fps, Play League 2026-12-06, MEASURED on four recordings) has
// shorter frames, a header of about 36 QPSK-like symbols instead of 13 (the frame still starts 3 before the run, its
// picture symbols are the ones after the run), bigger blocks and 45 units a row.
struct Format {
  int fps;                       // 60 or 90 (nominal)
  int w, h;                      // pixels
  int rows, units, unit;         // picture rows of 8 lines, units per row, cells per unit
  size_t stream;                 // picture cells a frame (the last row is short)
  int frame, long_every;         // symbols a frame, and every long_every-th frame one more
  int luma, chroma;              // cells per luma block (two, from cell 0), per chroma half (Cb then Cr, after them)
};
inline constexpr Format F60{60, 960, 720, 90, 60, 62, STREAM, 426, 7, 22, 9};
// 90 fps: 66 full rows of 45 units and 36 of a 67th (the frames' picture symbols carry 241 x 823 cells); 284 symbols a
// frame and every 11th 285 (90.09 Hz)
inline constexpr Format F90{90, 720, 536, 67, 45, 66, size_t(66 * 45 + 36) * 66, 284, 11, 23, 10};
// 540p60 (HDZero's narrow band: the OFDM on a 17 MHz clock, Resampler narrow; Play League 2026-12-06, MEASURED on one
// recording of a Nano 90): the 90 fps header and picture size with the 60 fps unit of 62 cells; 66 full rows of 45
// units and 30 of a 67th; 268 symbols a frame and every 3rd 269 (60.07 Hz on the 17 MHz clock)
inline constexpr Format F54{60, 720, 536, 67, 45, 62, size_t(66 * 45 + 30) * 62, 268, 3, 22, 9};

}  // namespace hdz

#include "frontend.h"

namespace hdz {

// Samples in, RGBX frames out. Single-threaded; nothing is allocated in push. While unlocked nothing is
// delivered (the caller keeps showing its last frame).
struct DecoderOptions {  // outside Decoder: GCC rejects `= {}` of a nested struct with member initializers
  double offset_hz = -1.98e6;  // where the carrier sits in the input
  int avg_cycles = 8;          // scattered-pilot cycles the channel estimate averages
  int antennas = 1;            // 2: push takes the second antenna's samples too (FrontEnd)
  bool narrow = false;         // the narrow band (540p60): 17 MS/s (FrontEnd)
};

class Decoder {
 public:
  using Options = DecoderOptions;
  using FrameFn = std::function<void(const uint8_t *rgbx)>;  // format().w * h * 4 bytes, valid during the call
  explicit Decoder(Options o = {});
  Decoder(const Decoder &) = delete;  // the front end's callback points at this object: hold it by pointer
  Decoder &operator=(const Decoder &) = delete;
  void push(const int16_t *iq, size_t pairs, const FrameFn &on_frame, const int16_t *iq_b = nullptr);
  Status status() const { return fe_.status(); }
  const Osd &osd() const { return fe_.osd(); }  // the data link's state (same thread as push)
  const Format &format() const { return fe_.format(); }  // of the frame on_frame has (same thread as push)
  Profile profile() const;  // seconds per stage so far

 private:
  FrontEnd fe_;
  std::vector<uint8_t> rgbx_;
  const FrameFn *on_frame_ = nullptr;
  FrontEnd::FrameFn on_cells_;
  Profile prof_;  // blocks and colour
};

}  // namespace hdz
