// Adaptive bitrate: follows what the network carries, up to the bitrate set in NewLink.
//
// Before each video frame is written, the link reports how many bytes are still on their way to the headset
// (tcp_queue.h). While the network keeps up, that queue drains between frames, and the smallest value over a short
// window is close to zero. When it carries less than the video, the queue stays (a "standing queue", as in CoDel):
// every frame waits behind the previous ones and the headset shows older and older pictures. The controller then sets
// the encoder bitrate just under what the network delivered meanwhile (the network was full, so that is its capacity),
// less what drains the queue within a second, and raises it back slowly once the queue is gone: quickly up
// to just below the rate that last overflowed, gently past it. A queue that stays longer than the floor's 3 s, at the
// lowest bitrate, is taken as the new zero: the stream then waits for the network rather than going lower.
#pragma once
#include <algorithm>
#include <cstdint>

namespace newlink {

class RateController {
 public:
  static constexpr int64_t kWindowMs = 50;        // standing queue: smallest sample over this window (4 or 5 frames)
  static constexpr float kHighMs = 25;            // standing queue that lowers the bitrate
  static constexpr float kLowMs = 8;              // below this, the bitrate may go up
  static constexpr float kSkipMs = 60;            // frames are left out while the queue is this long
  static constexpr int64_t kDownEveryMs = 300;    // time for a lower bitrate to show in the queue
  static constexpr int64_t kUpAfterMs = 2000;     // calm time after a decrease before going up again
  static constexpr int64_t kForgetMs = 30000;     // the rate that overflowed is forgotten after this

  // max_kbps: the bitrate set in NewLink, per eye; the floor is a fifth of it, at least 8 Mb/s per eye.
  void Reset(int max_kbps, int64_t now_ms) {
    max_ = std::max(1000, max_kbps);
    min_ = std::min(max_, std::max(8000, max_ / 5));
    kbps_ = max_;
    overflow_kbps_ = 0;
    overflow_ms_ = last_down_ms_ = now_ms - kUpAfterMs;
    started_ = false;
    win_min_ = kNone;
    for (auto& b : floor_) b = kNone;
    floor_slot_ms_ = now_ms;
    skip_ = false;
    standing_ms_ = 0;
  }
  void set_enabled(bool on) {
    enabled_ = on;
    if (!on) { kbps_ = max_; skip_ = false; }
  }
  bool enabled() const { return enabled_; }

  // A sample taken just before writing a frame: bytes not delivered yet, and bytes written so far on the connection.
  // Returns true when the bitrate changed.
  bool OnSample(int64_t unacked, uint64_t written, int64_t now_ms) {
    if (!started_) { started_ = true; win_start_ = now_ms; win_written_ = written; win_unacked_ = unacked; }
    // Floor of the raw values over the last ~3 s (it absorbs any constant offset of the measure).
    while (now_ms - floor_slot_ms_ >= kSlotMs) {
      floor_slot_ms_ += kSlotMs;
      slot_ = (slot_ + 1) % kSlots;
      floor_[slot_] = kNone;
      if (now_ms - floor_slot_ms_ > kSlotMs * kSlots) floor_slot_ms_ = now_ms;   // long pause: start over
    }
    floor_[slot_] = std::min(floor_[slot_], unacked);
    int64_t floor = kNone;
    for (int64_t b : floor_) floor = std::min(floor, b);
    win_min_ = std::min(win_min_, unacked - floor);
    if (now_ms - win_start_ < kWindowMs) return false;
    const int64_t standing = win_min_;
    // Delivered during the window, both eyes, in kb/s (bits per ms).
    const double delivered_kbps = double(int64_t(written - win_written_) - (unacked - win_unacked_)) * 8.0 /
                                  double(now_ms - win_start_);
    win_start_ = now_ms;
    win_written_ = written;
    win_unacked_ = unacked;
    win_min_ = kNone;
    // Bytes to milliseconds at the current video rate (both eyes share the connection): kb/s are bits per ms.
    standing_ms_ = float(double(standing) * 8.0 / (2.0 * kbps_));
    if (!enabled_) return false;
    if (standing_ms_ > kSkipMs) skip_ = true;
    else if (standing_ms_ < kHighMs) skip_ = false;
    const int before = kbps_;
    if (standing_ms_ > kHighMs) {
      if (now_ms - last_down_ms_ >= kDownEveryMs) {
        // At least 15 % lower; under 90 % of the delivered rate per eye, less the rate that empties the queue in 1 s.
        const double by_network = delivered_kbps / 2 * 0.9 - double(standing) * 8.0 / 1000.0 / 2;
        if (now_ms - overflow_ms_ > kDownEveryMs * 2 || kbps_ > overflow_kbps_) overflow_kbps_ = kbps_;
        overflow_ms_ = now_ms;
        kbps_ = std::max(min_, int(std::min(kbps_ * 0.85, by_network > 0 ? by_network : kbps_ * 0.6)));
        last_down_ms_ = now_ms;
      }
    } else if (standing_ms_ < kLowMs && kbps_ < max_ && now_ms - last_down_ms_ >= kUpAfterMs) {
      if (overflow_kbps_ && now_ms - overflow_ms_ > kForgetMs) overflow_kbps_ = 0;
      const int close_to = overflow_kbps_ ? overflow_kbps_ * 9 / 10 : max_;
      const int step = kbps_ < close_to ? std::max(max_ / 50, kbps_ / 20)   // about 1 s from the floor to close to the limit
                                    : std::max(250, max_ / 100);        // then 1 % of the maximum every 50 ms
      kbps_ = std::min(max_, kbps_ + step);
      if (before < close_to) kbps_ = std::min(kbps_, close_to);   // stop at `close_to` first, then go on gently
    }
    return kbps_ != before;
  }

  int kbps() const { return enabled_ ? kbps_ : max_; }
  int max_kbps() const { return max_; }
  bool skip() const { return enabled_ && skip_; }
  float standing_ms() const { return standing_ms_; }

 private:
  static constexpr int64_t kNone = INT64_MAX;
  static constexpr int kSlots = 6;
  static constexpr int64_t kSlotMs = 500;
  bool enabled_ = true, started_ = false;
  uint64_t win_written_ = 0;
  int64_t win_unacked_ = 0;
  int max_ = 60000, min_ = 12000, kbps_ = 60000, overflow_kbps_ = 0;
  int64_t overflow_ms_ = 0, last_down_ms_ = 0, win_start_ = 0, win_min_ = kNone, floor_slot_ms_ = 0;
  int64_t floor_[kSlots] = {kNone, kNone, kNone, kNone, kNone, kNone};
  int slot_ = 0;
  bool skip_ = false;
  float standing_ms_ = 0;
};

}  // namespace newlink
