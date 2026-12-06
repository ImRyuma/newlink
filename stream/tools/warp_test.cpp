// warp_test: checks the edge compression with a moving centre (nl_protocol.h, EdgeWarp::Forward / Inverse), which the
// PC (warp shader) and the headset (display shader) must agree on: both ends of the picture stay at both ends, the
// centre zone stays 1:1, the mapping goes back and forth unchanged and never folds, and c = 0.5 is the mirrored
// mapping of before.
#include <cmath>
#include <cstdio>
#include <initializer_list>

#include "../src/nl_protocol.h"

using nlp::EdgeWarp;

static int failures = 0;
static void Check(bool ok, const char* what) {
  std::printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
  if (!ok) failures++;
}

// The mapping before the centre could move (the headset shader's Warp1), for c = 0.5.
static float Mirrored(const EdgeWarp& w, float x) {
  const float u = std::fabs(x - 0.5f), t = u > w.h ? u - w.h : 0.0f;
  const float g = w.k * (u < w.h ? u : w.h) + w.k * t + w.q * t * t;
  return 0.5f + (x < 0.5f ? -1.0f : 1.0f) * g / w.r;
}

int main() {
  const float r = 0.75f, e = 0.25f;
  const EdgeWarp w = EdgeWarp::Make(EdgeWarp::CenterForOneToOne(e, r), e, r);
  std::printf("      centre zone %.3f of the picture, k %.4f, centre kept within %.3f..%.3f\n", w.center, w.k,
              w.ClampCenter(0), w.ClampCenter(1));
  Check(w.on && std::fabs(w.k - 1) < 1e-4f, "the centre zone is 1:1");
  float same = 0;
  for (int i = 0; i <= 1000; i++) same = std::fmax(same, std::fabs(w.Forward(i / 1000.0f, 0.5f) - Mirrored(w, i / 1000.0f)));
  Check(same < 1e-5f, "centred, it is the mirrored mapping of before");
  bool ends = true, monotonic = true, one_to_one = true, density = true;
  float worst = 0, min_slope = 1e9f;
  for (float c0 : {0.0f, 0.2f, 0.35f, 0.5f, 0.6f, 0.75f, 1.0f}) {
    const float c = w.ClampCenter(c0);
    ends = ends && std::fabs(w.Forward(0, c)) < 1e-5f && std::fabs(w.Forward(1, c) - 1) < 1e-5f;
    float prev = -1;
    for (int i = 0; i <= 2000; i++) {
      const float u = i / 2000.0f, v = w.Forward(u, c);
      worst = std::fmax(worst, std::fabs(w.Inverse(v, c) - u));
      if (v <= prev) monotonic = false;
      if (i) min_slope = std::fmin(min_slope, (v - prev) * 2000.0f);
      prev = v;
    }
    // Inside the zone one picture pixel is one encoded pixel (slope k / r in 0..1 units, times r encoded size).
    const float du = 0.001f;
    for (float d : {-w.h + du, 0.0f, w.h - du - du}) {
      const float slope = (w.Forward(c + d + du, c) - w.Forward(c + d, c)) / du * r;
      one_to_one = one_to_one && std::fabs(slope - 1) < 1e-2f;
    }
    // The border density is e times the centre's on both sides.
    const float sl = (w.Forward(du, c) - w.Forward(0, c)) / du * r, sr = (w.Forward(1, c) - w.Forward(1 - du, c)) / du * r;
    density = density && std::fabs(sl - e) < 0.02f && std::fabs(sr - e) < 0.02f;
  }
  std::printf("      round trip off by %.2e at most, smallest density %.3f\n", worst, min_slope * r);
  Check(ends, "both ends of the picture stay at both ends, wherever the centre is");
  Check(worst < 1e-4f, "encoded and back gives the same point");
  Check(monotonic, "the mapping never folds");
  Check(one_to_one, "the centre zone stays 1:1 where it moves");
  Check(density, "the border density stays as set on both sides");
  Check(std::fabs(nlp::FoveaCoord(255) - 1) < 1e-6f && nlp::FoveaCoord(0) == 0, "the centre byte covers 0..1");
  std::printf(failures ? "%d failed\n" : "all passed\n", failures);
  return failures ? 1 : 0;
}
