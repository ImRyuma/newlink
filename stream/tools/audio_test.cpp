// audio_test: captures the default output for a few seconds and prints the level (checks AudioCapture).
#include <atomic>
#include <cmath>
#include <cstdio>
#include <string>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include "../src/audio.h"
int main(int argc, char** argv) {
  for (auto& n : newlink::ListRenderDevices()) std::printf("output: %s\n", n.c_str());
  std::atomic<int> blocks{0};
  std::atomic<double> peak{0};
  newlink::AudioCapture cap;
  cap.Start(argc > 1 ? argv[1] : "", [&](const int16_t* p, size_t n) {
    blocks++;
    for (size_t i = 0; i < n * 2; i++) if (std::abs(p[i]) > peak) peak = std::abs(p[i]);
  }, [](const std::string& s) { std::printf("%s\n", s.c_str()); });
  Sleep(3000);
  cap.Stop();
  std::printf("blocks %d (expected ~300 when sound plays), peak %.0f\n", blocks.load(), peak.load());
}
