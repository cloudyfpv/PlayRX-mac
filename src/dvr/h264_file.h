// One H.264 MP4 file. macOS: AVFoundation (h264_file_mac.mm, Apple's hardware encoder). Windows: written with Windows Media Foundation's sink writer (the H.264 encoder built into Windows,
// on the graphics card when it has one; no ffmpeg). Fragmented MP4: the file plays while it is still being
// written, and what was written survives a crash. Pictures go in as BGRX (the decoder's frames); the sink writer
// converts to the encoder's YUV itself. Not thread-safe: one thread per file (COM is initialised by the caller).
#pragma once
#include <cstdint>
#include <string>

#ifdef _WIN32
struct IMFSinkWriter;
#endif

namespace arx {

class H264File {
public:
  struct Format {
    int width = 720, height = 480;
    int par_num = 8, par_den = 9;          // pixel aspect ratio: 720 x 480 shown 4:3 -> 8:9 (PAL 720 x 576: 16:15)
    int fps_num = 60000, fps_den = 1001;   // the decoder's field rate (NTSC); PAL 50 / 1
    int bitrate = 3000000;                 // bits per second (~1.35 GB per hour)
    bool high = true;                      // H.264 High profile (Windows' encoder is Baseline unless asked: worse at the same size)
  };
  H264File() = default;
  ~H264File();
  H264File(const H264File &) = delete;
  H264File &operator=(const H264File &) = delete;

  // Creates the file. False (and error() says why) if Media Foundation can't.
  bool open(const std::wstring &path, const Format &f);
  // One picture (top row first, width * 4 bytes per row) at t_100ns since the file began (increasing).
  bool write(const uint8_t *bgrx, int64_t t_100ns);
  // Finishes the file (the last fragment and the index). Safe to call twice.
  void close();
#ifdef _WIN32
  bool is_open() const { return _w != nullptr; }
#else
  bool is_open() const { return _m != nullptr; }
#endif
  const std::string &error() const { return _err; }
  uint64_t frames() const { return _frames; }

  // MFStartup / MFShutdown, once per process (reference counted).
  static bool startup();
  static void shutdown();

private:
#ifdef _WIN32
  bool open_as(const std::wstring &path, const Format &f);
  IMFSinkWriter *_w = nullptr;
  unsigned long _stream = 0;
#else
  struct Impl;  // macOS: h264_file_mac.mm (AVFoundation); Linux: h264_file_linux.cpp (ffmpeg)
  Impl *_m = nullptr;
#endif
  Format _f;
  int64_t _last_t = -1;
  uint64_t _frames = 0;
  std::string _err;
};

}  // namespace arx
