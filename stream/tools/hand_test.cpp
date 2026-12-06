// hand_test: checks the tracked-hand skeleton (driver/hand_tracked.h) without SteamVR. OpenXR joints are made from a
// SteamVR hand (open, then bent) placed somewhere in the room; turned back into bones relative to a device pose, they
// must give that hand again. Also checks the gestures and the grip pose taken from the palm.
#include <cmath>
#include <cstdio>

#include "../driver/hand_tracked.h"

using namespace newlink;
using namespace newlink::hand_detail;

static int failures = 0;
static void Check(bool ok, const char* what) {
  std::printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
  if (!ok) failures++;
}

// Largest difference between two poses' bones (positions in metres, orientations as 1 - |dot|).
static void Compare(const vr::VRBoneTransform_t* a, const vr::VRBoneTransform_t* b, float* pos, float* rot,
                    int from = 0, int to = 26) {
  *pos = *rot = 0;
  for (int i = from; i < to; i++) {
    for (int k = 0; k < 3; k++) *pos = std::fmax(*pos, std::fabs(a[i].position.v[k] - b[i].position.v[k]));
    const float d = std::fabs(a[i].orientation.w * b[i].orientation.w + a[i].orientation.x * b[i].orientation.x +
                              a[i].orientation.y * b[i].orientation.y + a[i].orientation.z * b[i].orientation.z);
    *rot = std::fmax(*rot, 1 - d);
  }
}

static void RoundTrip(bool left, const FingerCurl& curl, const char* what) {
  vr::VRBoneTransform_t ref[kHandBones];
  BuildHand(left, curl, ref);
  // The device somewhere in the room, turned.
  const Q dq = {0.8660254f, 0.0f, 0.5f, 0.0f};
  const V dp = {0.3f, 1.2f, -0.4f};
  Pose g[26];
  Globals(ref, g);
  HandJointPose joints[kTrackedHandJoints];
  const Axes& axes = AxesFor(left);
  for (int b = 1; b < 26; b++) {
    const Q q = Mul(dq, Mul(g[b].q, Conj(axes.to_bone[b])));   // joint rotation = bone rotation / to_bone
    const V p = Add(dp, Rot(dq, g[b].p));
    joints[b].q[0] = q.x; joints[b].q[1] = q.y; joints[b].q[2] = q.z; joints[b].q[3] = q.w;
    joints[b].p[0] = p.x; joints[b].p[1] = p.y; joints[b].p[2] = p.z;
  }
  const float device_q[4] = {dq.x, dq.y, dq.z, dq.w}, device_p[3] = {dp.x, dp.y, dp.z};
  vr::VRBoneTransform_t out[kHandBones];
  BuildTrackedHand(left, device_q, device_p, joints, out);
  float pos, rot;
  Compare(ref, out, &pos, &rot);
  float apos, arot;
  Compare(ref, out, &apos, &arot, 26, 31);
  std::printf("      %s %s: position %.6f m, rotation %.6f (aux bones: %.6f m, %.6f)\n", left ? "left" : "right", what,
              pos, rot, apos, arot);
  char label[96];
  std::snprintf(label, sizeof label, "%s hand %s comes back unchanged", left ? "left" : "right", what);
  Check(pos < 1e-4f && rot < 1e-5f, label);
}

int main() {
  for (bool left : {false, true}) {
    RoundTrip(left, FingerCurl{}, "open");
    FingerCurl fist;
    fist.thumb = 0.8f; fist.index = 1; fist.middle = 0.6f; fist.ring = 0.9f; fist.pinky = 0.3f;
    RoundTrip(left, fist, "bent");
  }
  {  // OpenXR -Z runs along the bone: index proximal joint, open hand, right.
    vr::VRBoneTransform_t ref[kHandBones];
    BuildHand(false, FingerCurl{}, ref);
    Pose g[26];
    Globals(ref, g);
    const Q joint = Mul(g[7].q, Conj(AxesFor(false).to_bone[7]));
    const V minus_z = Rot(joint, {0, 0, -1});
    const V along = Norm(Sub(g[8].p, g[7].p));
    Check(Dot(minus_z, along) > 0.999f, "joint -Z points to the next joint");
    // +Y out of the back: bending the index moves its tip against +Y.
    FingerCurl c;
    c.index = 0.3f;
    vr::VRBoneTransform_t bent[kHandBones];
    BuildHand(false, c, bent);
    Pose gb[26];
    Globals(bent, gb);
    const V y = Rot(joint, {0, 1, 0});
    Check(Dot(y, Sub(gb[10].p, g[10].p)) < 0, "joint +Y is the back of the finger");
  }
  {  // Gestures.
    HandJointPose j[kTrackedHandJoints];
    for (auto& p : j) { p.p[0] = 0; p.p[1] = 0; p.p[2] = 0; }
    j[5].p[0] = 0.01f;            // thumb tip 1 cm from the index tip
    for (int tip : {15, 20, 25}) j[tip].p[2] = -0.10f;   // fingers out
    float pinch, fist;
    HandGestures(j, &pinch, &fist);
    Check(pinch == 1 && fist == 0, "pinch with an open hand");
    j[5].p[0] = 0.06f;
    for (int tip : {15, 20, 25}) j[tip].p[2] = -0.04f;   // fingers in
    HandGestures(j, &pinch, &fist);
    Check(pinch == 0 && fist == 1, "fist without a pinch");
  }
  {  // Grip from palm: right hand palm down, fingers forward: grip -Z towards the thumb (left), +X into the palm (up).
    const float palm[4] = {0, 0, 0, 1};
    float g[4];
    PalmToGrip(false, palm, g);
    const Q q = {g[3], g[0], g[1], g[2]};
    const V mz = Rot(q, {0, 0, -1}), x = Rot(q, {1, 0, 0});
    Check(mz.x < -0.99f && x.y > 0.99f, "right grip from the palm");
    PalmToGrip(true, palm, g);
    const Q ql = {g[3], g[0], g[1], g[2]};
    const V mzl = Rot(ql, {0, 0, -1}), xl = Rot(ql, {1, 0, 0});
    Check(mzl.x > 0.99f && xl.y < -0.99f, "left grip from the palm");
  }
  {  // Smoothing: a still hand with 3 mm of tremor, then a hand moving at 1 m/s, sampled at 90 Hz.
    HandSmoother sm;
    unsigned seed = 1;
    auto noise = [&seed]() { seed = seed * 1103515245u + 12345u; return (float((seed >> 8) & 0xFFFF) / 65535.0f - 0.5f) * 0.006f; };
    HandJointPose j[kTrackedHandJoints];
    float in_dev = 0, out_dev = 0;
    for (int f = 0; f < 270; f++) {
      for (auto& p : j) { p.p[0] = noise(); p.p[1] = 1.0f + noise(); p.p[2] = noise(); p.q[0] = p.q[1] = p.q[2] = 0; p.q[3] = 1; }
      const float raw = std::fabs(j[0].p[0]);
      sm.Apply(j, int64_t(f) * 11111111, 0.5f);
      if (f > 90) { in_dev = std::fmax(in_dev, raw); out_dev = std::fmax(out_dev, std::fabs(j[0].p[0])); }
    }
    std::printf("      still hand: tremor %.2f mm in, %.2f mm out\n", in_dev * 1000, out_dev * 1000);
    Check(out_dev < in_dev * 0.5f, "smoothing calms a still hand");
    float lag = 0;
    for (int f = 270; f < 360; f++) {
      const float x = float(f - 270) / 90.0f;   // 1 m/s
      for (auto& p : j) { p.p[0] = x; p.p[1] = 1.0f; p.p[2] = 0; p.q[0] = p.q[1] = p.q[2] = 0; p.q[3] = 1; }
      sm.Apply(j, int64_t(f) * 11111111, 0.5f);
      lag = x - j[0].p[0];
    }
    std::printf("      hand at 1 m/s: %.1f cm behind\n", lag * 100);
    Check(lag < 0.03f, "smoothing follows a fast hand");
  }
  {  // Ring finger apart from the little finger.
    for (bool left : {false, true}) {
      FingerCurl c;
      c.ring = 0.45f;
      c.pinky = 0.9f;
      vr::VRBoneTransform_t b[kHandBones];
      BuildHand(left, c, b);
      const float before = BentAmount(left, b, 17);
      SeparateRing(left, b);
      const float after = BentAmount(left, b, 17), pinky = BentAmount(left, b, 22);
      std::printf("      %s: ring %.2f -> %.2f, little finger %.2f\n", left ? "left" : "right", before, after, pinky);
      Check(std::fabs(before - 0.45f) < 0.02f && after < 0.15f && std::fabs(pinky - 0.9f) < 0.02f,
            left ? "left ring finger opens when only the little finger bends" : "right ring finger opens when only the little finger bends");
      FingerCurl f;
      f.ring = f.pinky = 0.9f;
      BuildHand(left, f, b);
      SeparateRing(left, b);
      Check(std::fabs(BentAmount(left, b, 17) - 0.9f) < 0.02f, "a fist keeps its ring finger");
    }
  }
  std::printf(failures ? "%d failed\n" : "all passed\n", failures);
  return failures ? 1 : 0;
}
