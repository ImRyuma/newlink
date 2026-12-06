// rate_test: checks the adaptive bitrate (driver/rate_control.h) against a simulated network without a headset. Both
// eyes are written every 1/90 s at the controller's bitrate into a link that carries a set capacity; the controller
// sees the bytes still queued before each frame, with a constant offset as Windows' counters may have.
#include <algorithm>
#include <cstdio>

#include "../driver/rate_control.h"

using namespace newlink;

static int failures = 0;
static void Check(bool ok, const char* what) {
  std::printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
  if (!ok) failures++;
}

struct Net {
  double queue = 0;        // bytes not delivered yet
  double written = 0;      // bytes written so far
  double capacity_mbps;    // both eyes together
};

struct Result { double mean_kbps = 0, max_delay_ms = 0, mean_delay_ms = 0; int skipped = 0, frames = 0; };

// Runs from t0 to t1 (ms); statistics only from `from`.
static Result Run(RateController& rc, Net& net, double& t, double t1, double from, bool* changed = nullptr) {
  Result r;
  const double period = 1000.0 / 90;
  int n = 0;
  for (; t < t1; t += period) {
    net.queue = std::max(0.0, net.queue - net.capacity_mbps * 1e6 / 8 * period / 1000);
    const bool skip = rc.skip();
    for (int eye = 0; eye < 2; eye++) {
      if (rc.OnSample(int64_t(net.queue) + 123456, uint64_t(net.written), int64_t(t)) && changed) *changed = true;
      if (!skip) { net.queue += rc.kbps() * 1000.0 / 8 / 90; net.written += rc.kbps() * 1000.0 / 8 / 90; }
    }
    if (t < from) continue;
    const double delay = net.queue * 8 / (net.capacity_mbps * 1000);   // ms until this frame is delivered
    r.max_delay_ms = std::max(r.max_delay_ms, delay);
    r.mean_delay_ms += delay;
    r.mean_kbps += rc.kbps();
    r.skipped += skip;
    n++;
  }
  if (n) { r.mean_kbps /= n; r.mean_delay_ms /= n; }
  r.frames = n;
  return r;
}

int main() {
  const int max = 75000;   // per eye, 150 Mb/s in all
  {
    RateController rc;
    rc.Reset(max, 0);
    Net net{0, 0, 300};
    double t = 0;
    bool changed = false;
    Result r = Run(rc, net, t, 20000, 1000, &changed);
    std::printf("      fast network: %.0f kb/s per eye, delay max %.1f ms\n", r.mean_kbps, r.max_delay_ms);
    Check(!changed && r.skipped == 0, "a network faster than the video keeps the full bitrate");
  }
  {
    RateController rc;
    rc.Reset(max, 0);
    Net net{0, 0, 300};
    double t = 0;
    Run(rc, net, t, 5000, 5000);
    net.capacity_mbps = 80;   // the Wi-Fi drops to about half the video
    Result first = Run(rc, net, t, 6500, 5000);
    std::printf("      drop to 80 Mb/s, first 1.5 s: delay max %.0f ms, %d frames left out, now %d kb/s per eye\n",
                first.max_delay_ms, first.skipped, rc.kbps());
    Check(first.max_delay_ms < 150, "the first drop costs less than 150 ms");
    Check(rc.kbps() * 2 <= 80000, "the bitrate goes under the network's within 1.5 s");
    Result steady = Run(rc, net, t, 30000, 10000);
    std::printf("      80 Mb/s, steady: %.0f kb/s per eye (%.0f %% of the network), delay mean %.1f ms, max %.0f ms, "
                "%d frames left out of %d\n", steady.mean_kbps, steady.mean_kbps * 2 / 800, steady.mean_delay_ms,
                steady.max_delay_ms, steady.skipped, steady.frames);
    Check(steady.mean_kbps * 2 > 0.65 * 80000, "it uses most of the network");
    Check(steady.mean_delay_ms < 20 && steady.max_delay_ms < 60, "and keeps the delay short");
    net.capacity_mbps = 300;   // back to normal
    Result back = Run(rc, net, t, 45000, 30000);
    std::printf("      back to 300 Mb/s: %d kb/s per eye after 15 s\n", rc.kbps());
    Check(rc.kbps() == max, "the full bitrate comes back");
    Check(back.skipped == 0, "no frame left out once the network is back");
  }
  {
    RateController rc;
    rc.Reset(max, 0);
    rc.set_enabled(false);
    Net net{0, 0, 80};
    double t = 0;
    Run(rc, net, t, 5000, 0);
    Check(rc.kbps() == max && !rc.skip(), "turned off, the bitrate stays as set");
  }
  {
    RateController rc;
    rc.Reset(max, 0);
    Net net{0, 0, 10};   // far below the floor (15 Mb/s per eye)
    double t = 0;
    Run(rc, net, t, 3000, 0);
    std::printf("      10 Mb/s network: %d kb/s per eye\n", rc.kbps());
    Check(rc.kbps() == 15000, "it never goes under the floor");
  }
  std::printf(failures ? "%d failed\n" : "all passed\n", failures);
  return failures ? 1 : 0;
}
