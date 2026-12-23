// H264File on Linux (a Raspberry Pi): ffmpeg encodes. On a Pi 4 the hardware H.264 encoder (h264_v4l2m2m, the
// VideoCore's), so recording costs little CPU; elsewhere (or a Pi 5, which has none) libx264 at its fastest
// preset. Fragmented MP4 like Windows / macOS: what was written survives a crash and plays while it grows.
// Pictures go in as BGRX on ffmpeg's stdin at a constant frame rate: a picture is repeated to fill a gap and
// dropped when it comes early, so the file's time stays in step with the race clock (Replay lines up by time).
#include "h264_file.h"

#include <signal.h>
#include <unistd.h>

#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <vector>

#include "log.h"
#include "child_process.h"

namespace arx {

struct H264File::Impl {
  Child ff;
  double fps = 59.94;
  int64_t next = 0;  // the frame number ffmpeg expects next
  std::vector<uint8_t> last;
};

namespace {
std::once_flag g_probe;
std::string g_encoder;  // "h264_v4l2m2m", "libx264" or "" (no ffmpeg)

void probe() {
  const std::string enc = run_capture({"ffmpeg", "-hide_banner", "-encoders"});
  if (enc.empty()) {
    KP_LOGW("dvr: ffmpeg not found (sudo apt install ffmpeg): no recording");
    return;
  }
  const bool hw = enc.find("h264_v4l2m2m") != std::string::npos && std::filesystem::exists("/dev/video11");
  if (hw) g_encoder = "h264_v4l2m2m";
  else if (enc.find("libx264") != std::string::npos) g_encoder = "libx264";
  KP_LOGI("dvr: ffmpeg with %s", g_encoder.empty() ? "no H.264 encoder" : g_encoder == "libx264" ? "libx264 (software)" : "the hardware H.264 encoder");
}

bool write_all(int fd, const uint8_t *p, size_t n) {
  while (n > 0) {
    const ssize_t k = ::write(fd, p, n);
    if (k < 0 && errno == EINTR) continue;
    if (k <= 0) return false;
    p += k;
    n -= static_cast<size_t>(k);
  }
  return true;
}
}  // namespace

bool H264File::startup() {
  signal(SIGPIPE, SIG_IGN);  // ffmpeg ending early must not end the app
  std::call_once(g_probe, probe);
  return !g_encoder.empty();
}
void H264File::shutdown() {}

H264File::~H264File() { close(); }

bool H264File::open(const std::wstring &path, const Format &f) {
  close();
  _f = f;
  _last_t = -1;
  _frames = 0;
  _err.clear();
  std::call_once(g_probe, probe);
  if (g_encoder.empty()) {
    _err = "no H.264 encoder: install ffmpeg (sudo apt install ffmpeg)";
    return false;
  }
  const std::string out = std::filesystem::path(path).string();
  const std::string size = std::to_string(f.width) + "x" + std::to_string(f.height);
  const std::string rate = std::to_string(f.fps_num) + "/" + std::to_string(f.fps_den);
  const double fps = static_cast<double>(f.fps_num) / f.fps_den;
  const std::string gop = std::to_string(static_cast<int>(fps * 2 + 0.5));  // a key frame every 2 s (scrubbing)
  std::vector<std::string> a = {"ffmpeg", "-hide_banner", "-loglevel", "error", "-y",
                                "-f", "rawvideo", "-pix_fmt", "bgr0", "-s", size, "-framerate", rate, "-i", "pipe:0",
                                "-vf", "setsar=" + std::to_string(f.par_num) + "/" + std::to_string(f.par_den) + ",format=yuv420p",
                                "-c:v", g_encoder, "-b:v", std::to_string(f.bitrate), "-g", gop};
  if (g_encoder == "libx264") a.insert(a.end(), {"-preset", "ultrafast", "-tune", "zerolatency", "-bf", "0"});
  a.insert(a.end(), {"-movflags", "+frag_keyframe+empty_moov+default_base_moof", "-frag_duration", "2000000", "-f", "mp4", out});
  Child c = spawn(a, true);
  if (c.pid <= 0) {
    _err = "could not start ffmpeg";
    return false;
  }
  _m = new Impl;
  _m->ff = c;
  _m->fps = fps;
  return true;
}

bool H264File::write(const uint8_t *bgrx, int64_t t_100ns) {
  if (!_m) return false;
  if (t_100ns <= _last_t) return true;
  const size_t bytes = static_cast<size_t>(_f.width) * _f.height * 4;
  const int64_t idx = std::llround(static_cast<double>(t_100ns) * _m->fps / 1e7);
  if (idx < _m->next) return true;  // early: the frame for this slot of time is already written
  // a gap: repeat the previous picture until this one's slot (a long gap is not filled: the file just jumps)
  int64_t repeat = idx - _m->next;
  if (repeat > static_cast<int64_t>(_m->fps * 2) || _m->last.empty()) repeat = 0;
  for (int64_t i = 0; i < repeat; i++)
    if (!write_all(_m->ff.stdin_fd, _m->last.data(), bytes)) {
      _err = "ffmpeg stopped";
      return false;
    }
  if (!write_all(_m->ff.stdin_fd, bgrx, bytes)) {
    _err = "ffmpeg stopped";
    return false;
  }
  _m->last.assign(bgrx, bgrx + bytes);
  _m->next = idx + 1;
  _last_t = t_100ns;
  _frames++;
  return true;
}

void H264File::close() {
  if (!_m) return;
  if (_m->ff.stdin_fd >= 0) ::close(_m->ff.stdin_fd);  // end of input: ffmpeg finishes the file
  reap(_m->ff.pid, 10000);
  delete _m;
  _m = nullptr;
}

}  // namespace arx
