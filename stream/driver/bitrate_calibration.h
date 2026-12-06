// Encoder bitrate calibration: some hardware encoders make far more bits than they are asked for (AMD's HEVC encoder
// on a Radeon 610M made three times the bitrate it was given, at every bitrate, while its H.264 encoder was right).
// Such an encoder fills the network with more than NewLink planned, and the adaptive bitrate (rate_control.h) only
// lowers what the encoder is told, so the stream would stay three times over.
//
// The calibration compares, over windows of about 2 s, the bytes the encoder made with the bytes it was given (each
// frame's share of the bitrate it had). When it makes clearly more, two windows in a row, that ratio is its gain, and
// it is then given the bitrate divided by the gain. Making less is normal (a still picture needs few bits): the gain
// then fades by 2 % per window towards 1, in case the overshoot came from the content and not from the encoder.
// Windows with more than two key frames, large by nature, are left out.
#pragma once
#include <algorithm>
#include <cstddef>

namespace newlink {

class BitrateCalibration {
 public:
  static constexpr float kOverRatio = 1.2f;     // made / given above this, two windows in a row: the gain is learned
  static constexpr float kBand = 1.15f;         // a ratio this close to the learned gain changes nothing
  static constexpr float kMaxGain = 5.0f;       // the encoder is given at least a fifth of the bitrate
  static constexpr float kFade = 0.98f;         // per window without overshoot, the gain goes 2 % back towards 1
  static constexpr int kMaxKeyFrames = 2;       // per window

  void Reset(int fps) {
    window_frames_ = std::max(30, fps * 2);
    gain_ = 1.0f;
    over_windows_ = 0;
    frames_ = keys_ = 0;
    made_ = asked_ = 0;
    last_ratio_ = 0;
  }

  // The bitrate to give the encoder for `want_kbps` (what NewLink wants per eye).
  int EncoderKbps(int want_kbps) const {
    return std::max(1, int(want_kbps / gain_ + 0.5f));
  }

  // One encoded frame: its size, the bitrate the encoder had for it, and whether it was a key frame. Returns true
  // when the gain changed (the encoder must then be given EncoderKbps again).
  bool Add(size_t bytes, int given_kbps, bool key, int fps) {
    if (window_frames_ == 0) Reset(fps);
    made_ += double(bytes);
    asked_ += given_kbps * 1000.0 / 8 / std::max(1, fps);
    frames_++;
    if (key) keys_++;
    if (frames_ < window_frames_) return false;
    const bool usable = keys_ <= kMaxKeyFrames && asked_ > 0;
    const double ratio = usable ? made_ / asked_ : 0;
    frames_ = keys_ = 0;
    made_ = asked_ = 0;
    if (!usable) return false;
    last_ratio_ = float(ratio);
    const float before = gain_;
    // The ratio measures the encoder's gain whenever the picture needs all the bits it is given. Within kBand of the
    // learned gain nothing changes, so a steady encoder keeps a steady bitrate.
    if (ratio > kOverRatio && ratio > gain_ * kBand) {
      if (++over_windows_ >= 2) gain_ = std::min(kMaxGain, float(ratio));
    } else {
      over_windows_ = 0;
      if (ratio < gain_ / kBand) gain_ = std::max(1.0f, gain_ * kFade);
    }
    return gain_ != before;
  }

  float gain() const { return gain_; }              // made / given, learned; 1: the encoder makes what it is given
  float last_ratio() const { return last_ratio_; }  // last window's made / given

 private:
  int window_frames_ = 0;
  float gain_ = 1.0f;
  int over_windows_ = 0;
  int frames_ = 0, keys_ = 0;
  double made_ = 0, asked_ = 0;
  float last_ratio_ = 0;
};

}  // namespace newlink
