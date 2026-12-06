// audio_dsp_test: checks the capture's sound conversion without any audio device (StereoResampler, DriftBuffer).
#include <cmath>
#include <cstdio>
#include <vector>

#include "../src/audio.h"

static int failures = 0;
static void Check(bool ok, const char* what) {
  std::printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
  if (!ok) failures++;
}

int main() {
  const double kPi = 3.14159265358979;
  {  // 44.1 kHz stereo sine at 1 kHz, sent in uneven packets: 48000 frames out per second, same tone, same level.
    newlink::StereoResampler rs;
    rs.Configure(44100, 2, 0);
    std::vector<float> in(44100 * 2), out;
    for (int i = 0; i < 44100; i++) in[size_t(i) * 2] = in[size_t(i) * 2 + 1] = float(0.5 * std::sin(2 * kPi * 1000 * i / 44100.0));
    for (size_t at = 0, n = 441; at < 44100; at += n, n = n == 441 ? 97 : 441)
      rs.Process(in.data() + at * 2, std::min<size_t>(n, 44100 - at), &out);
    const size_t frames = out.size() / 2;
    Check(frames >= 47995 && frames <= 48001, "44.1 kHz -> 48 kHz: frame count");
    double err = 0, peak = 0;
    for (size_t i = 100; i < frames - 100; i++) {
      const double want = 0.5 * std::sin(2 * kPi * 1000 * double(i) / 48000.0);
      err = std::max(err, std::fabs(out[i * 2] - want));
      peak = std::max(peak, double(std::fabs(out[i * 2])));
    }
    std::printf("      max error %.4f, peak %.3f\n", err, peak);
    Check(err < 0.01, "44.1 kHz -> 48 kHz: no break between packets");
    Check(peak > 0.49 && peak < 0.51, "44.1 kHz -> 48 kHz: level kept");
  }
  {  // 5.1 (FL FR FC LFE BL BR): centre in both ears at -3 dB, LFE dropped, rears on their side.
    newlink::StereoResampler rs;
    rs.Configure(48000, 6, 0x3F);
    const float f[3 * 6] = {0, 0, 1, 0, 0, 0,   0, 0, 0, 1, 0, 0,   0, 0, 0, 0, 1, 0};
    std::vector<float> out;
    rs.Process(f, 3, &out);  // a 48 kHz packet of n frames gives n - 1 now, the last one with the next packet
    Check(out.size() == 4, "5.1: frames out");
    Check(std::fabs(out[0] - 0.7071f) < 1e-3 && std::fabs(out[1] - 0.7071f) < 1e-3, "5.1: centre in both ears");
    Check(out[2] == 0 && out[3] == 0, "5.1: LFE left out");
    out.clear();
    rs.Process(f, 1, &out);
    Check(out.size() == 2 && std::fabs(out[0] - 0.7071f) < 1e-3 && out[1] == 0, "5.1: rear left on the left");
  }
  {  // Mono in both ears.
    newlink::StereoResampler rs;
    rs.Configure(48000, 1, 0);
    const float f[2] = {0.25f, 0.25f};
    std::vector<float> out;
    rs.Process(f, 2, &out);
    Check(out.size() == 2 && out[0] == 0.25f && out[1] == 0.25f, "mono: both ears");
  }
  {  // Drift buffer: silent until 20 ms, then steady; a writer 0.1 % fast or slow (real clocks: about 0.01 %) stays near
     // 20 ms.
    newlink::DriftBuffer b;
    std::vector<float> block(480 * 2, 0.1f), mix(480 * 2);
    b.Push(block.data(), 480);
    std::fill(mix.begin(), mix.end(), 0.0f);
    Check(!b.MixInto(mix.data(), 480) && mix[0] == 0, "drift: waits for 20 ms");
    b.Push(block.data(), 480);
    Check(b.MixInto(mix.data(), 480) && std::fabs(mix[0] - 0.1f) < 1e-6, "drift: plays once 20 ms are queued");
    std::vector<float> fast(481 * 2, 0.1f), slow(479 * 2, 0.1f);
    for (int i = 0; i < 2000; i++) { b.Push(fast.data(), i % 2 ? 481 : 480); std::fill(mix.begin(), mix.end(), 0.0f); b.MixInto(mix.data(), 480); }
    std::printf("      level after a fast writer: %zu frames\n", b.level());
    Check(b.level() < 1800, "drift: a fast writer does not pile up");
    bool gaps = false;
    for (int i = 0; i < 2000; i++) { b.Push(slow.data(), i % 2 ? 479 : 480); std::fill(mix.begin(), mix.end(), 0.0f); if (!b.MixInto(mix.data(), 480)) gaps = true; }
    std::printf("      level after a slow writer: %zu frames\n", b.level());
    Check(!gaps, "drift: a slow writer never runs dry");
  }
  std::printf(failures ? "%d failed\n" : "all passed\n", failures);
  return failures ? 1 : 0;
}
