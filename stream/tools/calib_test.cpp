// calib_test: checks the encoder bitrate calibration (driver/bitrate_calibration.h) with simulated encoders: one that
// makes the bitrate it is given, one that makes three times more (as AMD's HEVC encoder on a Radeon 610M did), and
// pictures that need fewer bits than given (a still scene). No GPU needed.
#include <algorithm>
#include <cmath>
#include <cstdio>

#include "../driver/bitrate_calibration.h"

using namespace newlink;

static int failures = 0;
static void Check(bool ok, const char* what) {
  std::printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
  if (!ok) failures++;
}

constexpr int kFps = 90;

// Encodes `seconds` of video at `want_kbps`. The encoder makes `gain` times what it is given, capped at what the
// picture needs (`need_kbps`, 0: any amount). A key frame every `key_every` frames (0: none) is 5 times larger.
// Returns the bitrate actually made over the last second, in kb/s.
static double Run(BitrateCalibration& c, double gain, int want_kbps, double seconds, int need_kbps = 0, int key_every = 0) {
  int given = c.EncoderKbps(want_kbps);
  double last_bytes = 0;
  const int frames = int(seconds * kFps);
  for (int i = 0; i < frames; i++) {
    double kbps = given * gain;
    if (need_kbps > 0) kbps = std::min<double>(kbps, need_kbps);
    const bool key = key_every > 0 && i % key_every == 0;
    double bytes = kbps * 1000 / 8 / kFps * (key ? 5 : 1);
    if (i >= frames - kFps) last_bytes += bytes;
    if (c.Add(size_t(bytes), given, key, kFps)) given = c.EncoderKbps(want_kbps);
  }
  return last_bytes * 8 / 1000;
}

int main() {
  {
    BitrateCalibration c;
    c.Reset(kFps);
    const double made = Run(c, 1.0, 75000, 30);
    Check(c.gain() == 1.0f, "an encoder that makes its bitrate is left alone");
    Check(std::fabs(made - 75000) < 1000, "  and makes 75 Mb/s");
  }
  {
    BitrateCalibration c;
    c.Reset(kFps);
    Run(c, 1.0, 75000, 30, 0, 90);
    Check(c.gain() == 1.0f, "a key frame a second does not count as overshoot");
    c.Reset(kFps);
    Run(c, 2.0, 75000, 30, 0, 30);
    Check(c.gain() == 1.0f, "windows full of key frames are left out");
  }
  {
    BitrateCalibration c;
    c.Reset(kFps);
    Run(c, 1.1, 75000, 30);
    Check(c.gain() == 1.0f, "10 % over is tolerated");
  }
  {
    BitrateCalibration c;
    c.Reset(kFps);
    double made = Run(c, 3.0, 75000, 3.5);
    Check(c.gain() == 1.0f, "a 3x encoder is not corrected after a single window");
    made = Run(c, 3.0, 75000, 10);
    std::printf("      3x encoder: gain %.2f, %.0f kb/s made for 75000\n", c.gain(), made);
    Check(std::fabs(c.gain() - 3.0f) < 0.05f, "a 3x encoder's gain is learned");
    Check(std::fabs(made - 75000) < 2000, "  and it then makes about 75 Mb/s");
    made = Run(c, 3.0, 75000, 60);
    Check(std::fabs(c.gain() - 3.0f) < 0.05f && std::fabs(made - 75000) < 2000, "  and stays there");
    made = Run(c, 3.0, 30000, 10);
    Check(std::fabs(made - 30000) < 1000, "  and follows a lower bitrate (adaptive bitrate)");
    // A still picture for a minute: the gain fades, then complex pictures bring it back.
    Run(c, 3.0, 75000, 60, 20000);
    const float faded = c.gain();
    std::printf("      after a still minute: gain %.2f\n", faded);
    Check(faded < 3.0f && faded >= 1.0f, "  a still scene lets the gain fade");
    made = Run(c, 3.0, 75000, 10);
    Check(std::fabs(made - 75000) < 2000, "  moving pictures bring it back within 10 s");
  }
  {
    BitrateCalibration c;
    c.Reset(kFps);
    Run(c, 8.0, 75000, 30);
    Check(c.gain() == BitrateCalibration::kMaxGain, "the gain is capped (the encoder gets at least a fifth)");
  }
  {
    BitrateCalibration c;
    c.Reset(kFps);
    Run(c, 1.0, 75000, 60, 10000);
    Check(c.gain() == 1.0f, "a still scene on a faithful encoder changes nothing");
  }
  std::printf("%s\n", failures ? "FAILED" : "all passed");
  return failures ? 1 : 0;
}
