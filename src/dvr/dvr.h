// The DVR: every slot's picture recorded all the time as H.264 MP4 (h264_file.h), in segments of a few minutes:
//   <dir>/<YYYY-MM-DD>/<HHMMSS>_slot<N>_<pilot>.mp4  and beside it  ...mp4.json  (slot, pilot, channel, start and
//   end in epoch ms, frames, keep). The .json is what the Replay page lines up with races.
// Live video never waits on it: frame() only copies the newest picture into the slot's recorder, whose own thread
// encodes (a picture it can't take in time is skipped). Oldest segments go when the folder passes the size limit;
// segments marked keep never do.
#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace arx {

class Dvr {
public:
  static constexpr int kSlots = 8;
  static constexpr double kSegmentS = 300;  // a new file every 5 minutes

  Dvr();
  ~Dvr();
  // Where, how much, on / off, how good. Safe to call again: a new folder or bitrate closes the open files (each
  // finished where it was started) and goes on in new ones. mbps: megabits a second for an analog picture
  // (720 x 480, 60 a second); scaled: bigger or faster pictures (HDZero) get more, else every feed gets exactly mbps.
  void configure(const std::filesystem::path &dir, double max_gb, bool on, double mbps = 4, bool scaled = true);
  void stop();

  // From the decoder threads: slot n's newest picture (B, G, R, x), copied.
  // Static: what a receiver with no signal shows; recorded only while the slot is held or filled. Stray: a lone picture
  // out of a very weak signal; recorded, but never a reason for a new file.
  enum class Kind { Picture, Static, Stray };
  void frame(int slot, const uint8_t *bgrx, int w, int h, Kind kind = Kind::Picture);
  // A feed that is lost: its recording goes on this long (static, else black) and into the same file if it is back
  void set_hold(double s) { _hold = s; }
  // Who is in the slot (the next segment carries it; a change of pilot starts a new segment).
  void set_pilot(int slot, const std::string &name, const std::string &channel, int64_t pilot_id);
  // While slot n sends no pictures: true = record on, in black (its static comes through frame(), if it has any);
  // false = its file ends after the hold.
  void set_fill(int slot, bool on);
  // Close every slot's file now and go on in a new one: a race just finished is then in finished files, which
  // carry their index (a file still being recorded has none, so seeking in it is slow: the Replay page, OBS).
  void cut();

  struct Segment {
    std::string rel;           // path under the folder, '/' separated ("2026-11-13/120501_slot1_Pilot.mp4")
    int slot = 0;
    std::string pilot, channel;
    int64_t pilot_id = 0;
    int64_t start_ms = 0, end_ms = 0;  // epoch; end 0 = still recording
    uint64_t frames = 0, bytes = 0;
    int w = 0, h = 0;
    bool keep = false;
  };
  // Segments overlapping [from_ms, to_ms] (0 = open-ended), slot 0 = all, oldest first.
  std::vector<Segment> segments(int64_t from_ms, int64_t to_ms, int slot = 0);
  bool set_keep(const std::string &rel, bool keep);
  // Delete recordings (the .mp4 and its .json) by their rel path. Only files this DVR lists; never one still
  // being recorded. Kept files go only with force_kept. A file being read this instant is tried again.
  struct Removed {
    int deleted = 0, live = 0, kept = 0, failed = 0;
    uint64_t bytes = 0;
  };
  Removed remove(const std::vector<std::string> &rels, bool force_kept);
  std::string status_json();  // on, folder, limit, used, free, recording per slot, error
  // For the app's state, asked for often (no disk access): {on, run_s, slots, waiting, error}. run_s: seconds recorded
  // since recording was switched on (or the app started); it stands still while no slot has a picture. waiting: slots whose
  // feed was lost for longer than the hold: that file is finished, and a new one starts when the feed is back. {slot, id (new
  // for each loss), after (the hold, s)}
  std::string brief_json();
  std::filesystem::path dir();

private:
  struct Rec;
  void run(Rec &r);
  void housekeeping();
  void scan();
  static bool write_meta(const std::filesystem::path &root, const Segment &s);
  void set_recording(Rec &r, bool on);  // with _m held: the slot's state and the run clock
  std::string error_now();              // with _m held
  std::mutex _m;  // _dir, _max, _on, _mbps, _segs, _err, the run clock, Rec::err
  std::filesystem::path _dir;
  double _max_gb = 100;
  bool _on = false;
  double _mbps = 4;
  std::atomic<double> _hold{10};
  std::atomic<int> _losses{0};        // counts lost feeds: the id in brief_json's waiting
  bool _scaled = true;
  int _active = 0;                    // slots recording now
  double _run_s = 0, _run_t0 = 0;     // the run clock: seconds so far, and when the current stretch began
  std::vector<Segment> _segs;
  std::string _err;
  std::unique_ptr<Rec> _rec[kSlots + 1];
  std::thread _house;
  std::atomic<bool> _stop{false};
  std::condition_variable _hcv;
};

}  // namespace arx
