// The DVR: see dvr.h.
#include "dvr.h"
#include "perf.h"

#ifdef _WIN32
#include <windows.h>
#include <objbase.h>
#endif

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <numeric>
#include <sstream>

#include "h264_file.h"

namespace fs = std::filesystem;

namespace arx {

namespace {
#ifndef _WIN32
// macOS: paths are UTF-8 already; std::filesystem converts
std::string narrow(const std::wstring &w) {
  const auto u = fs::path(w).u8string();
  return std::string(u.begin(), u.end());
}
std::wstring widen(const std::string &s) { return fs::path(std::u8string(s.begin(), s.end())).wstring(); }
#define localtime_s(tm, t) localtime_r(t, tm)
#else
std::string narrow(const std::wstring &w) {
  if (w.empty()) return {};
  const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
  std::string s(n, '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
  return s;
}
std::wstring widen(const std::string &s) {
  if (s.empty()) return {};
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
  std::wstring w(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), w.data(), n);
  return w;
}
#endif
double steady_s() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
int64_t epoch_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}
std::string jq(const std::string &s) {
  std::string o = "\"";
  for (char c : s) {
    if (c == '"' || c == '\\') o += '\\', o += c;
    else if (static_cast<unsigned char>(c) < 0x20) o += ' ';
    else o += c;
  }
  return o + "\"";
}
double jnum(const std::string &j, const char *k, double def = 0) {
  const std::string key = std::string("\"") + k + "\":";
  const size_t p = j.find(key);
  return p == std::string::npos ? def : std::strtod(j.c_str() + p + key.size(), nullptr);
}
std::string jstr(const std::string &j, const char *k) {
  const std::string key = std::string("\"") + k + "\":\"";
  size_t p = j.find(key);
  if (p == std::string::npos) return {};
  p += key.size();
  std::string o;
  for (; p < j.size() && j[p] != '"'; p++) {
    if (j[p] == '\\' && p + 1 < j.size()) p++;
    o += j[p];
  }
  return o;
}
std::string safe_name(const std::string &s) {
  std::string o;
  for (char c : s) {
    if (std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_') o += c;
    else if (c == ' ' && !o.empty() && o.back() != '_') o += '_';
    if (o.size() >= 24) break;
  }
  return o.empty() ? "pilot" : o;
}
// pictures a second by their size; 0 = NTSC (the format's own 59.94)
int fps_of(int w, int h) {
  if (h == 576 || h == 768) return 50;    // PAL (768: with a 16:9 camera's bars)
  if (w == 960) return 60;                // HDZero (960 lines: with a 16:9 camera's bars)
  if (w == 1440 && h == 1080) return 30;  // HDZero 1080p30
  if (w == 720 && h == 536) return 90;    // HDZero 90 fps (Nano 90)
  return 0;
}
// Bits a second for a w x h picture. mbps is for 720 x 480 at 60; a bigger or faster one needs more, but less than
// in proportion (neighbouring pixels and pictures are more alike).
int bitrate_for(double mbps, bool scaled, int w, int h) {
  double k = 1;
  if (scaled) {
    const int fps = fps_of(w, h);
    k = std::max(1.0, std::pow(static_cast<double>(w) * h * (fps ? fps : 60) / (720.0 * 480 * 60), 0.75));
  }
  return static_cast<int>(mbps * k * 1e6);
}
}  // namespace

struct Dvr::Rec {
  int slot = 0;
  std::thread th;
  std::mutex m;
  std::condition_variable cv;
  // the newest picture, handed over by frame()
  std::vector<uint8_t> back;
  int w = 0, h = 0;
  double t = 0;
  bool fresh = false;
  std::string pilot, channel;
  int64_t pilot_id = 0;
  uint64_t pilot_gen = 0;
  // the recorder thread's own
  H264File file;
  Segment seg;
  fs::path root;             // the folder the open file is in (Settings may have moved on)
  int bitrate = 0;
  std::string err;           // (Dvr::_m) why this slot can't record; cleared when it can
  double seg_t0 = 0, last_frame = 0, last_meta = 0, retry_at = 0;
  uint64_t seg_pilot_gen = 0;
  std::vector<uint8_t> work;
  std::atomic<bool> recording{false};
  std::atomic<bool> fill{false};
  std::atomic<int> lost{0};            // its feed was lost and its file finished: which loss (0 = not waiting for a feed)
  std::atomic<int> lost_after{0};      // ... after this many seconds
  Kind kind = Kind::Picture; // of the picture in back (under m)
  std::atomic<double> came{0};         // when frame() last had a picture (not static)
  std::atomic<bool> want_static{false};
  double last_any = 0;       // the last from frame(), static too
  double last_pic = 0;       // the last picture
  uint64_t pics = 0;         // pictures since this pilot's recording began
  std::atomic<bool> retry_now{false};  // the settings changed: don't sit out the wait after a failure
  std::string rel_now;
  int64_t since_ms = 0;
};

Dvr::Dvr() {
  for (int i = 1; i <= kSlots; i++) {
    _rec[i] = std::make_unique<Rec>();
    _rec[i]->slot = i;
  }
}

Dvr::~Dvr() { stop(); }

void Dvr::configure(const fs::path &dir, double max_gb, bool on, double mbps, bool scaled) {
  bool moved;
  {
    std::lock_guard<std::mutex> l(_m);
    moved = dir != _dir;
    _dir = dir;
    _max_gb = std::max(1.0, max_gb);
    if (on && !_on) _run_s = 0, _run_t0 = steady_s();  // a new run
    _on = on;
    _mbps = std::clamp(mbps, 0.5, 100.0), _scaled = scaled;
    _err.clear();
    for (int i = 1; i <= kSlots; i++) _rec[i]->err.clear(), _rec[i]->retry_now = true;
  }
  if (moved) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) {
      std::lock_guard<std::mutex> l(_m);
      std::error_code e2;
      _err = dir.has_root_path() && !fs::exists(dir.root_path(), e2) ? "the drive with the recordings folder isn't there (" + narrow(dir.root_path().wstring()) + ")"
                                                                     : "can't use the recordings folder: " + ec.message();
    }
    scan();
  }
  // start the threads once
  for (int i = 1; i <= kSlots; i++)
    if (!_rec[i]->th.joinable()) _rec[i]->th = std::thread([this, i] { run(*_rec[i]); });
  if (!_house.joinable()) _house = std::thread([this] { housekeeping(); });
  for (int i = 1; i <= kSlots; i++) _rec[i]->cv.notify_all();
  _hcv.notify_all();
}

void Dvr::stop() {
  if (_stop.exchange(true)) return;
  for (int i = 1; i <= kSlots; i++) {
    _rec[i]->cv.notify_all();
    if (_rec[i]->th.joinable()) _rec[i]->th.join();
  }
  _hcv.notify_all();
  if (_house.joinable()) _house.join();
}

fs::path Dvr::dir() {
  std::lock_guard<std::mutex> l(_m);
  return _dir;
}

void Dvr::frame(int slot, const uint8_t *bgrx, int w, int h, Kind kind) {
  if (slot < 1 || slot > kSlots || _stop) return;
  Rec &r = *_rec[slot];
  if (kind == Kind::Static) {  // only where it is wanted, and not between the last pictures of a fading signal
    if (!r.want_static || steady_s() - r.came < 0.5) return;
  } else {
    r.came = steady_s();
  }
  {
    std::unique_lock<std::mutex> l(r.m, std::try_to_lock);
    if (!l.owns_lock()) return;  // the recorder is taking the last one: skip this picture, never wait
    r.back.assign(bgrx, bgrx + static_cast<size_t>(w) * h * 4);
    r.w = w, r.h = h, r.t = steady_s(), r.kind = kind;
    r.fresh = true;
  }
  r.cv.notify_one();
}

void Dvr::set_pilot(int slot, const std::string &name, const std::string &channel, int64_t pilot_id) {
  if (slot < 1 || slot > kSlots) return;
  Rec &r = *_rec[slot];
  std::lock_guard<std::mutex> l(r.m);
  if (r.pilot == name && r.channel == channel && r.pilot_id == pilot_id) return;
  r.pilot = name, r.channel = channel, r.pilot_id = pilot_id;
  r.pilot_gen++;
}

void Dvr::set_fill(int slot, bool on) {
  if (slot >= 1 && slot <= kSlots) _rec[slot]->fill = on;
}

void Dvr::cut() {
  for (int slot = 1; slot <= kSlots; slot++) {
    Rec &r = *_rec[slot];
    if (!r.recording) continue;  // nothing open to finish
    std::lock_guard<std::mutex> l(r.m);
    r.pilot_gen++;  // the next picture starts a new segment, as a change of pilot does
  }
}

bool Dvr::write_meta(const fs::path &root, const Segment &s) {
  const fs::path p = root / fs::path(widen(s.rel + ".json"));
  std::ofstream f(p, std::ios::binary | std::ios::trunc);
  if (!f) return false;
  f << "{\"slot\":" << s.slot << ",\"pilot\":" << jq(s.pilot) << ",\"pilot_id\":" << s.pilot_id << ",\"channel\":" << jq(s.channel)
    << ",\"start_ms\":" << s.start_ms << ",\"end_ms\":" << s.end_ms << ",\"frames\":" << s.frames << ",\"w\":" << s.w << ",\"h\":" << s.h
    << ",\"keep\":" << (s.keep ? "true" : "false") << "}\n";
  return true;
}

void Dvr::set_recording(Rec &r, bool on) {
  if (r.recording == on) return;
  r.recording = on;
  if (on) {
    if (_active++ == 0) _run_t0 = steady_s();
  } else if (--_active == 0) {
    _run_s += steady_s() - _run_t0;
  }
}

std::string Dvr::error_now() {
  std::string e = _err;
  for (int i = 1; i <= kSlots && e.empty(); i++)
    if (!_rec[i]->err.empty()) e = "slot " + std::to_string(i) + ": " + _rec[i]->err;
  return e;
}

void Dvr::run(Rec &r) {
  arx::perf::name_thread("slot " + std::to_string(r.slot) + " DVR");  // (H.264 recording)
#ifdef _WIN32
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
#endif
  const bool mf = H264File::startup();
  auto finish = [&]() {
    if (!r.file.is_open()) return;
    r.file.close();
    r.seg.end_ms = r.seg.start_ms + static_cast<int64_t>((r.last_frame - r.seg_t0) * 1000);
    r.seg.frames = r.file.frames();
    std::error_code ec;
    r.seg.bytes = fs::file_size(r.root / fs::path(widen(r.seg.rel)), ec);
    write_meta(r.root, r.seg);
    {
      std::lock_guard<std::mutex> l(_m);
      if (r.root == _dir)
        for (auto &s : _segs)
          if (s.rel == r.seg.rel) { r.seg.keep = s.keep; s = r.seg; }
      set_recording(r, false);
    }
  };
  while (!_stop) {
    bool fresh;
    Kind kind;
    int w, h;
    double t;
    uint64_t pgen;
    std::string pilot, channel;
    int64_t pid;
    {
      std::unique_lock<std::mutex> l(r.m);
      r.cv.wait_for(l, std::chrono::milliseconds(r.want_static ? 100 : 500), [&] { return r.fresh || _stop.load(); });
      fresh = r.fresh;
      if (fresh) std::swap(r.back, r.work);
      r.fresh = false;
      kind = r.kind;
      w = r.w, h = r.h, t = r.t, pgen = r.pilot_gen;
      pilot = r.pilot, channel = r.channel, pid = r.pilot_id;
    }
    bool on, scaled;
    double mbps;
    fs::path root;
    {
      std::lock_guard<std::mutex> l(_m);
      on = _on && mf;
      root = _dir;
      mbps = _mbps, scaled = _scaled;
    }
    const double now = steady_s();
    if (r.file.is_open() && root != r.root) finish();  // the folder was changed: this file ends where it is
    if (!on || root.empty()) {
      finish();
      r.lost = 0;
      continue;
    }
    if (pgen != r.seg_pilot_gen) r.pics = 0, r.lost = 0;  // someone else, or another channel
    const bool open = r.file.is_open(), same = open && w == r.seg.w && h == r.seg.h;
    if (fresh && kind == Kind::Stray && open && !same) fresh = false;
    if (fresh && kind != Kind::Static) r.last_pic = now, r.pics++;
    // the feed is lost: hold on for a while, if there was a recording to speak of (not a picture left from the last channel)
    const double hold = r.pics >= 30 ? _hold.load() : 0;
    const bool held = open && now - r.last_pic <= hold;
    r.want_static = r.fill || (open && hold > 0);
    if (fresh && kind == Kind::Static && !r.fill && !(held && same)) fresh = false;
    if (fresh) r.last_any = now;
    else if ((r.fill || held) && now - r.last_any > 0.5) {  // no signal, and wanted: a black picture, ~10 a second
      if (r.file.is_open()) w = r.seg.w, h = r.seg.h;
      else if (w <= 0 || h <= 0) w = 720, h = 480;
      r.work.assign(static_cast<size_t>(w) * h * 4, 0);
      t = now;
      fresh = true;
    }
    if (!fresh) {
      // no picture: the pilot left or lost signal (a second's grace: a skipped picture is not a loss)
      if (open && !r.fill && now - r.last_pic > std::max(1.0, hold)) {
        finish();
        // (a few stray pictures while waiting are no return, and no new loss)
        if (r.pics >= 30) r.lost_after = static_cast<int>(std::lround(hold)), r.lost = ++_losses;
        r.pics = 0, r.want_static = false;
      }
      continue;
    }
    const bool rotate = !r.file.is_open() || t - r.seg_t0 >= kSegmentS || w != r.seg.w || h != r.seg.h || pgen != r.seg_pilot_gen
                        || r.bitrate != bitrate_for(mbps, scaled, w, h);
    if (rotate) {
      finish();
      if (r.retry_now.exchange(false)) r.retry_at = 0;
      if (now < r.retry_at) continue;
      // a new segment: <dir>/<date>/<time>_slotN_<pilot>.mp4
      const int64_t start = epoch_ms() - static_cast<int64_t>((now - t) * 1000);
      const std::time_t tt = static_cast<std::time_t>(start / 1000);
      std::tm lt{};
      localtime_s(&lt, &tt);
      char day[16], hms[16];
      std::strftime(day, sizeof day, "%Y-%m-%d", &lt);
      std::strftime(hms, sizeof hms, "%H%M%S", &lt);
      Segment s;
      s.rel = std::string(day) + "/" + hms + "_slot" + std::to_string(r.slot) + "_" + safe_name(pilot) + ".mp4";
      s.slot = r.slot, s.pilot = pilot, s.channel = channel, s.pilot_id = pid, s.start_ms = start, s.w = w, s.h = h;
      std::error_code ec;
      fs::create_directories(root / day, ec);
      H264File::Format fmt;
      fmt.width = w, fmt.height = h;
      fmt.bitrate = bitrate_for(mbps, scaled, w, h);
      {  // shown 4:3 whatever its size: 720 x 480 8:9, PAL 720 x 576 16:15, HDZero 960 x 720 (720 x 536 at 90 fps) and USB 640 x 480 square
        const int a = 4 * h, b = 3 * w, g = std::gcd(a, b);
        fmt.par_num = a / g, fmt.par_den = b / g;
      }
      if (const int fps = fps_of(w, h)) fmt.fps_num = fps, fmt.fps_den = 1;
      if (!r.file.open((root / fs::path(widen(s.rel))).wstring(), fmt)) {
        std::lock_guard<std::mutex> l(_m);
        r.err = r.file.error();
        r.retry_at = now + 10;
        continue;
      }
      r.seg = s;
      r.root = root;
      r.bitrate = fmt.bitrate;
      r.seg_t0 = t;
      r.seg_pilot_gen = pgen;
      r.last_meta = now;
      write_meta(root, s);
      std::lock_guard<std::mutex> l(_m);
      r.err.clear();
      r.rel_now = s.rel;
      r.since_ms = start;
      set_recording(r, true);
      if (root == _dir) _segs.push_back(s);
    }
    if (!r.file.write(r.work.data(), static_cast<int64_t>((t - r.seg_t0) * 1e7))) {
      {
        std::lock_guard<std::mutex> l(_m);
        r.err = r.file.error();
      }
      finish();  // (takes _m itself)
      r.retry_at = now + 10;
      continue;
    }
    r.last_frame = t;
    if (r.lost && (r.pics >= 30 || r.fill)) r.lost = 0;  // back, and recording
    if (now - r.last_meta > 30) {  // keep the end time on disk close to right (a crash loses at most 30 s of it)
      r.last_meta = now;
      Segment s = r.seg;
      s.end_ms = 0;
      s.frames = r.file.frames();
      write_meta(r.root, s);
    }
  }
  finish();
  if (mf) H264File::shutdown();
#ifdef _WIN32
  CoUninitialize();
#endif
}

void Dvr::scan() {
  std::vector<Segment> segs;
  const fs::path root = dir();
  std::error_code ec;
  for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
    const fs::path p = it->path();
    if (p.extension() != L".json" || p.stem().extension() != L".mp4") continue;
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    const std::string j = ss.str();
    Segment s;
    std::wstring rel = fs::relative(p, root, ec).wstring();
    rel.resize(rel.size() - 5);  // without .json
    std::replace(rel.begin(), rel.end(), L'\\', L'/');
    s.rel = narrow(rel);
    s.slot = static_cast<int>(jnum(j, "slot"));
    s.pilot = jstr(j, "pilot"), s.channel = jstr(j, "channel");
    s.pilot_id = static_cast<int64_t>(jnum(j, "pilot_id"));
    s.start_ms = static_cast<int64_t>(jnum(j, "start_ms"));
    s.end_ms = static_cast<int64_t>(jnum(j, "end_ms"));
    s.frames = static_cast<uint64_t>(jnum(j, "frames"));
    s.w = static_cast<int>(jnum(j, "w")), s.h = static_cast<int>(jnum(j, "h"));
    s.keep = j.find("\"keep\":true") != std::string::npos;
    std::error_code e2;
    s.bytes = fs::file_size(root / fs::path(rel), e2);
    if (e2) continue;  // the video is gone
    if (s.end_ms == 0) s.end_ms = s.start_ms + static_cast<int64_t>(s.frames * 1000 / 60);  // recording when the app stopped
    segs.push_back(s);
  }
  std::sort(segs.begin(), segs.end(), [](const Segment &a, const Segment &b) { return a.start_ms < b.start_ms; });
  std::lock_guard<std::mutex> l(_m);
  for (auto &s : segs)  // one a recorder has open right now: still recording
    for (int i = 1; i <= kSlots; i++)
      if (_rec[i]->recording && _rec[i]->rel_now == s.rel) s.end_ms = 0;
  _segs = std::move(segs);
}

void Dvr::housekeeping() {
  arx::perf::name_thread("DVR housekeeping");
  while (!_stop) {
    {
      std::unique_lock<std::mutex> l(_m);
      _hcv.wait_for(l, std::chrono::seconds(30), [&] { return _stop.load(); });
    }
    if (_stop) break;
    const fs::path root = dir();
    std::vector<Segment> old;
    double limit;
    {
      std::lock_guard<std::mutex> l(_m);
      limit = _max_gb * 1e9;
      old = _segs;
    }
    // sizes now (the open segments are growing)
    double used = 0;
    for (auto &s : old) {
      std::error_code ec;
      const uint64_t b = fs::file_size(root / fs::path(widen(s.rel)), ec);
      if (!ec) s.bytes = b;
      used += static_cast<double>(s.bytes);
    }
    // whatever the limit, keep 2 GB of the disk free (a small SD card on a Raspberry Pi, a full laptop drive)
    {
      std::error_code ec;
      const auto sp = fs::space(root, ec);
      constexpr double kReserve = 2e9;
      if (!ec && static_cast<double>(sp.available) < kReserve) limit = std::min(limit, std::max(0.0, used - (kReserve - static_cast<double>(sp.available))));
    }
    {  // the sizes back into the list (status_json's "used")
      std::lock_guard<std::mutex> l(_m);
      for (auto &s : _segs)
        for (const auto &o : old)
          if (o.rel == s.rel) { s.bytes = o.bytes; break; }
    }
    if (used <= limit) continue;
    std::sort(old.begin(), old.end(), [](const Segment &a, const Segment &b) { return a.start_ms < b.start_ms; });
    std::vector<std::string> gone;
    for (const auto &s : old) {
      if (used <= limit * 0.98) break;
      if (s.keep || s.end_ms == 0) continue;  // kept, or still recording
      std::error_code ec;
      fs::remove(root / fs::path(widen(s.rel)), ec);
      fs::remove(root / fs::path(widen(s.rel + ".json")), ec);
      used -= static_cast<double>(s.bytes);
      gone.push_back(s.rel);
      // the day's folder, if that was its last file
      const fs::path d = (root / fs::path(widen(s.rel))).parent_path();
      if (fs::is_empty(d, ec)) fs::remove(d, ec);
    }
    std::lock_guard<std::mutex> l(_m);
    _segs.erase(std::remove_if(_segs.begin(), _segs.end(), [&](const Segment &s) {
                  return std::find(gone.begin(), gone.end(), s.rel) != gone.end();
                }), _segs.end());
  }
}

std::vector<Dvr::Segment> Dvr::segments(int64_t from_ms, int64_t to_ms, int slot) {
  std::vector<Segment> out;
  const int64_t now = epoch_ms();
  fs::path root;
  {
    std::lock_guard<std::mutex> l(_m);
    root = _dir;
    for (const auto &s : _segs) {
      const int64_t end = s.end_ms ? s.end_ms : now;
      if (slot && s.slot != slot) continue;
      if (to_ms && s.start_ms > to_ms) continue;
      if (from_ms && end < from_ms) continue;
      out.push_back(s);
    }
  }
  for (auto &s : out) {  // sizes now (new and growing files were listed at 0)
    std::error_code ec;
    const uint64_t b = fs::file_size(root / fs::path(widen(s.rel)), ec);
    if (!ec) s.bytes = b;
  }
  return out;
}

bool Dvr::set_keep(const std::string &rel, bool keep) {
  Segment copy;
  {
    std::lock_guard<std::mutex> l(_m);
    auto it = std::find_if(_segs.begin(), _segs.end(), [&](const Segment &s) { return s.rel == rel; });
    if (it == _segs.end()) return false;
    it->keep = keep;
    copy = *it;
  }
  return write_meta(dir(), copy);
}

Dvr::Removed Dvr::remove(const std::vector<std::string> &rels, bool force_kept) {
  Removed r;
  const fs::path root = dir();
  std::vector<Segment> todo;
  {
    std::lock_guard<std::mutex> l(_m);
    for (const auto &rel : rels) {
      auto it = std::find_if(_segs.begin(), _segs.end(), [&](const Segment &s) { return s.rel == rel; });
      if (it == _segs.end()) { r.failed++; continue; }
      if (it->end_ms == 0) { r.live++; continue; }  // still recording
      if (it->keep && !force_kept) { r.kept++; continue; }
      todo.push_back(*it);
    }
  }
  std::vector<std::string> gone;
  for (const auto &s : todo) {
    const fs::path f = root / fs::path(widen(s.rel));
    std::error_code ec;
    uint64_t b = fs::file_size(f, ec);
    if (ec) b = s.bytes;
    bool ok = false;
    for (int tries = 0; tries < 6 && !ok; tries++) {  // the Replay player may be reading it this instant
      ec.clear();
      const bool gone = fs::remove(f, ec) && !ec;  // being read: Windows deletes it when the reader closes it
      std::error_code e2;
      ok = gone || !fs::exists(f, e2);
      if (!ok) std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }
    if (!ok) { r.failed++; continue; }
    fs::remove(root / fs::path(widen(s.rel + ".json")), ec);
    const fs::path d = f.parent_path();
    if (fs::is_empty(d, ec)) fs::remove(d, ec);
    r.deleted++, r.bytes += b;
    gone.push_back(s.rel);
  }
  std::lock_guard<std::mutex> l(_m);
  _segs.erase(std::remove_if(_segs.begin(), _segs.end(), [&](const Segment &s) {
                return std::find(gone.begin(), gone.end(), s.rel) != gone.end();
              }), _segs.end());
  return r;
}

std::string Dvr::brief_json() {
  std::lock_guard<std::mutex> l(_m);
  std::ostringstream o;
  o << "{\"on\":" << (_on ? "true" : "false") << ",\"run_s\":" << static_cast<int64_t>(_run_s + (_active ? steady_s() - _run_t0 : 0)) << ",\"slots\":[";
  bool first = true;
  for (int i = 1; i <= kSlots; i++)
    if (_rec[i]->recording) o << (first ? "" : ",") << i, first = false;
  o << "],\"waiting\":[";
  first = true;
  for (int i = 1; i <= kSlots; i++)
    if (const int id = _rec[i]->lost; _on && id)
      o << (first ? "" : ",") << "{\"slot\":" << i << ",\"id\":" << id << ",\"after\":" << _rec[i]->lost_after << "}", first = false;
  o << "],\"error\":" << jq(_on ? error_now() : std::string()) << "}";
  return o.str();
}

std::string Dvr::status_json() {
  fs::path root;
  double max_gb, used = 0;
  bool on;
  std::string err, rec;
  size_t n;
  {
    std::lock_guard<std::mutex> l(_m);
    root = _dir, max_gb = _max_gb, on = _on, err = error_now(), n = _segs.size();
    for (const auto &s : _segs) used += static_cast<double>(s.bytes);
    for (int i = 1; i <= kSlots; i++) {
      Rec &r = *_rec[i];
      if (!r.recording) continue;
      rec += (rec.empty() ? "" : ",") + std::string("{\"slot\":") + std::to_string(i) + ",\"since_ms\":" + std::to_string(r.since_ms) + ",\"file\":" + jq(r.rel_now) + "}";
    }
  }
  std::error_code ec;
  const auto sp = fs::space(root, ec);
  std::ostringstream o;
  o << "{\"on\":" << (on ? "true" : "false") << ",\"dir\":" << jq(narrow(root.wstring())) << ",\"max_gb\":" << max_gb
    << ",\"used_gb\":" << used / 1e9 << ",\"free_gb\":" << (ec ? -1.0 : static_cast<double>(sp.available) / 1e9)
    << ",\"segments\":" << n << ",\"error\":" << jq(err) << ",\"recording\":[" << rec << "]}";
  return o.str();
}

}  // namespace arx
